// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "../SceDisplay/SceDisplay.h"
#include <module/module.h>

#include "SceSharedFb.h"

#include <appmgr/functions.h>
#include <display/guest_frame.h>
#include <display/process_frames.h>
#include <display/state.h>
#include <gxm/types.h>

#include <kernel/memory.h>
#include <kernel/state.h>
#include <kernel/sysmem_state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

TRACY_MODULE_NAME(SceSharedFB);

struct SharedFbProcessState {
    MemState *mem = nullptr;
    SceUID pid = -1;
    SceUID fb_id = -1;
    int port_slot = -1;
    Address buffer = 0;
    SceUInt32 buffer_size = 0;
    MemBlockRef block;
    bool owner = false;
    bool registered = false;
    bool vsync = false;
};

static SceInt32 free_shared_fb_buffer(EmuEnvState &emuenv, MemState &mem, Address buffer, const MemBlockRef &block,
    SceUID fb_id, SceUID thread_id, bool owner) {
    SceInt32 result = 0;
    if (block) {
        result = free_block_by_uid(emuenv.kernel, mem, *emuenv.kernel.obj_store.get<SysmemState>(), fb_id, thread_id);
    } else if (owner) {
        result = free_secondary_process_memblock(emuenv, mem, fb_id, false, true);
    } else if (buffer) {
        free(mem, buffer);
    }
    if (result < 0)
        LOG_ERROR("Cannot release SharedFb buffer {} (UID {}): {}", log_hex(buffer), log_hex(fb_id), log_hex(result));
    return result;
}

struct SharedFbPort {
    SceInt32 index = -1;
    SceUID owner_pid = -1;
    const MemState *owner_mem = nullptr;
    std::shared_ptr<SharedFbProcessState> owner_state;
    SharedFbInfo info{};
    std::array<std::shared_ptr<SharedFbProcessState>, 16> processes{};
    std::array<SceUID, 8> requested_pids{};
    std::array<SceUID, 8> assigned_pids{};

    SharedFbPort() {
        requested_pids.fill(-1);
        assigned_pids.fill(-1);
    }
};

struct SharedFbState {
    std::mutex mutex;
    std::unordered_map<const MemState *, std::vector<std::shared_ptr<SharedFbProcessState>>> processes;
    std::array<SharedFbPort, 2> ports{};
    int current_port_slot = -1;
    SceUInt32 update_index = 0;
    SceUInt32 shell_render_port = 0;
};

static std::shared_ptr<SharedFbProcessState> find_process_state_locked(SharedFbState &state, const MemState &mem, SceUID fb_id) {
    const auto it = state.processes.find(&mem);
    if (it == state.processes.end())
        return {};
    const auto process = std::find_if(it->second.begin(), it->second.end(), [fb_id](const auto &candidate) {
        return candidate->fb_id == fb_id;
    });
    return process != it->second.end() ? *process : std::shared_ptr<SharedFbProcessState>{};
}

static int find_port_slot_by_index(const SharedFbState &state, SceInt32 index) {
    for (size_t slot = 0; slot < state.ports.size(); ++slot) {
        if (state.ports[slot].owner_state && state.ports[slot].index == index)
            return static_cast<int>(slot);
    }
    return -1;
}

static uint32_t get_capture_plane_for_process(EmuEnvState &emuenv, SceUID pid) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return 1;
    const std::lock_guard lock(processes->mutex);
    const auto process = std::ranges::find_if(processes->processes, [pid](const auto &candidate) {
        return candidate->pid == pid;
    });
    if (process == processes->processes.end())
        return 1;
    return (*process)->launch_status.budget_type == static_cast<SceUInt8>(AppMgrBudgetType::mini) ? 1 : 0;
}

static int find_process_slot(const SharedFbPort &port, SceUID pid) {
    for (size_t slot = 0; slot < port.processes.size(); ++slot) {
        if (port.processes[slot] && port.processes[slot]->pid == pid)
            return static_cast<int>(slot);
    }
    return -1;
}

static int find_process_slot(const SharedFbPort &port, const std::shared_ptr<SharedFbProcessState> &process) {
    for (size_t slot = 0; slot < port.processes.size(); ++slot) {
        if (port.processes[slot] == process)
            return static_cast<int>(slot);
    }
    return -1;
}

static void unregister_process(SharedFbPort &port, const std::shared_ptr<SharedFbProcessState> &process) {
    const int slot = find_process_slot(port, process);
    if (slot < 0)
        return;
    port.processes[slot].reset();
    for (auto &pid : port.requested_pids) {
        if (pid == process->pid)
            pid = -1;
    }
    for (auto &pid : port.assigned_pids) {
        if (pid == process->pid)
            pid = -1;
    }
}

static void set_update_buffer(SharedFbInfo &info, Address buffer) {
    SharedFbUpdateInfo update{};
    std::memcpy(&update, info.update.data(), sizeof(update));
    update.base = Ptr<void>(buffer);
    std::memcpy(info.update.data(), &update, sizeof(update));
}

static SharedFbInfo make_process_info(const SharedFbPort &port, const SharedFbProcessState &process) {
    SharedFbInfo info = port.info;
    info.base = Ptr<void>(process.buffer);
    info.size = static_cast<SceInt32>(process.buffer_size);
    if (!process.owner)
        set_update_buffer(info, process.buffer);
    return info;
}

static void erase_process_state_locked(SharedFbState &state, const std::shared_ptr<SharedFbProcessState> &process) {
    const auto it = state.processes.find(process->mem);
    if (it == state.processes.end())
        return;
    auto &processes = it->second;
    processes.erase(std::remove(processes.begin(), processes.end(), process), processes.end());
    if (processes.empty())
        state.processes.erase(it);
}

void release_shared_fb_process_state(EmuEnvState &emuenv, const MemState &mem) {
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return;
    std::vector<std::shared_ptr<SharedFbProcessState>> released_processes;
    {
        const std::lock_guard lock(state->mutex);
        const auto it = state->processes.find(&mem);
        if (it == state->processes.end())
            return;
        released_processes = std::move(it->second);
        for (const auto &process : released_processes) {
            if (process->port_slot < 0 || process->port_slot >= static_cast<int>(state->ports.size()))
                continue;
            auto &port = state->ports[process->port_slot];
            if (process->owner) {
                for (auto &child : port.processes) {
                    if (child)
                        child->registered = false;
                    child.reset();
                }
                port = SharedFbPort{};
                if (state->current_port_slot == process->port_slot)
                    state->current_port_slot = -1;
            } else {
                unregister_process(port, process);
            }
        }
        state->processes.erase(it);
    }
    for (const auto &process : released_processes) {
        free_shared_fb_buffer(emuenv, *process->mem, process->buffer, process->block, process->fb_id, 0, process->owner);
    }
}

void set_shared_fb_shell_render_port(EmuEnvState &emuenv, SceUInt32 port) {
    if (port > 1) {
        LOG_ERROR("Cannot set invalid SharedFb shell render port {}", port);
        return;
    }
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state) {
        LOG_ERROR("Cannot set SharedFb shell render port: state is unavailable");
        return;
    }
    const std::lock_guard lock(state->mutex);
    state->shell_render_port = port;
}

LIBRARY_INIT(SceSharedFb) {
    emuenv.kernel.obj_store.create<SharedFbState>();
}

EXPORT(SceUID, sceSharedFbCreate, SceInt32 index, Ptr<const SceSharedFbCreate> param) {
    TRACY_FUNC(sceSharedFbCreate, index, param);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    constexpr SceInt32 invalid_parameter = static_cast<SceInt32>(0x80200007U);
    constexpr SceInt32 no_port_available = static_cast<SceInt32>(0x80200002U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return permission_denied;
    if (index < 0 || !param)
        return invalid_parameter;
    SceSharedFbCreate create{};
    if (!read_guest_memory(caller->cpu->mem, param.address(), &create, sizeof(create)) || create.AllocMemSize == 0)
        return invalid_parameter;
    MemState &mem = caller->cpu->mem;
    MemBlockRef block;
    Address buffer;
    SceUID fb_id;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        auto &sysmem = *emuenv.kernel.obj_store.get<SysmemState>();
        const auto allocated = alloc_block(mem, sysmem, "SceSharedFb",
            *find_type_info(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW), create.AllocMemSize, {});
        if (!allocated)
            return RET_ERROR(allocated.error());
        block = *allocated;
        buffer = block->vbase;
        if (const SceInt32 error = open_block(emuenv.kernel, sysmem, block)) {
            free_block(mem, sysmem, block);
            return RET_ERROR(error);
        }
        fb_id = block->uid;
    } else {
        fb_id = allocate_secondary_process_memblock(emuenv, mem, "SceSharedFb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, create.AllocMemSize, buffer);
        if (fb_id < 0)
            return RET_ERROR(fb_id);
    }
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state) {
        free_shared_fb_buffer(emuenv, mem, buffer, block, fb_id, thread_id, true);
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    }

    try {
        auto process = std::make_shared<SharedFbProcessState>();
        process->mem = &caller->cpu->mem;
        process->pid = identity->pid;
        process->fb_id = fb_id;
        process->buffer = buffer;
        process->buffer_size = create.AllocMemSize;
        process->block = block;
        process->owner = true;
        process->port_slot = -1;
        const std::lock_guard lock(state->mutex);
        if (find_port_slot_by_index(*state, index) >= 0) {
            free_shared_fb_buffer(emuenv, mem, buffer, block, fb_id, thread_id, true);
            return no_port_available;
        }
        const auto port_it = std::find_if(state->ports.begin(), state->ports.end(), [](const auto &port) {
            return !port.owner_state;
        });
        if (port_it == state->ports.end()) {
            free_shared_fb_buffer(emuenv, mem, buffer, block, fb_id, thread_id, true);
            return no_port_available;
        }
        const int port_slot = static_cast<int>(std::distance(state->ports.begin(), port_it));
        process->port_slot = port_slot;
        state->processes[&caller->cpu->mem].push_back(process);
        auto &port = *port_it;
        port.index = index;
        port.owner_pid = identity->pid;
        port.owner_mem = &caller->cpu->mem;
        port.owner_state = process;
        port.info.base = Ptr<void>(buffer);
        port.info.size = static_cast<SceInt32>(create.AllocMemSize);
        return fb_id;
    } catch (const std::bad_alloc &) {
        {
            const std::lock_guard lock(state->mutex);
            const auto it = state->processes.find(&caller->cpu->mem);
            if (it != state->processes.end() && it->second.empty())
                state->processes.erase(it);
        }
        free_shared_fb_buffer(emuenv, mem, buffer, block, fb_id, thread_id, true);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

EXPORT(SceUID, _sceSharedFbOpen, SceInt32 index, SceUInt32 sdkVersion) {
    TRACY_FUNC(_sceSharedFbOpen, index, sdkVersion);
    constexpr SceInt32 invalid_parameter = static_cast<SceInt32>(0x80200007U);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    constexpr SceInt32 process_table_full = static_cast<SceInt32>(0x80200003U);
    (void)sdkVersion;
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (index < 0)
        return invalid_parameter;
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity)
        return not_registered;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    SceUInt32 buffer_size = 0;
    std::shared_ptr<SharedFbProcessState> owner;
    {
        const std::lock_guard lock(state->mutex);
        const int port_slot = find_port_slot_by_index(*state, index);
        if (port_slot < 0)
            return not_registered;
        owner = state->ports[port_slot].owner_state;
        buffer_size = static_cast<SceUInt32>(state->ports[port_slot].info.size);
        if (buffer_size == 0)
            return not_registered;
    }
    const Address buffer = alloc(caller->cpu->mem, buffer_size, "SceSharedFbShare");
    if (!buffer)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const SceUID fb_id = emuenv.kernel.get_next_uid();
    try {
        auto process = std::make_shared<SharedFbProcessState>();
        process->mem = &caller->cpu->mem;
        process->pid = identity->pid;
        process->fb_id = fb_id;
        process->buffer = buffer;
        process->buffer_size = buffer_size;
        process->registered = true;
        std::lock_guard lock(state->mutex);
        const int port_slot = find_port_slot_by_index(*state, index);
        if (port_slot < 0 || state->ports[port_slot].owner_state != owner) {
            free(caller->cpu->mem, buffer);
            return not_registered;
        }
        auto &port = state->ports[port_slot];
        const auto free_slot = std::find(port.processes.begin(), port.processes.end(), nullptr);
        if (free_slot == port.processes.end()) {
            free(caller->cpu->mem, buffer);
            return process_table_full;
        }
        process->port_slot = port_slot;
        state->processes[&caller->cpu->mem].push_back(process);
        *free_slot = process;
        LOG_INFO("SharedFb process {} registered on port {} (fb ID {}, buffer size {})",
            identity->pid, index, fb_id, buffer_size);
        return fb_id;
    } catch (const std::bad_alloc &) {
        {
            const std::lock_guard lock(state->mutex);
            const auto it = state->processes.find(&caller->cpu->mem);
            if (it != state->processes.end() && it->second.empty())
                state->processes.erase(it);
        }
        free(caller->cpu->mem, buffer);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

EXPORT(int, sceSharedFbGetInfo, SceUID fbId, Ptr<SharedFbInfo> info) {
    TRACY_FUNC(sceSharedFbGetInfo, fbId, info);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    SharedFbInfo result{};
    {
        const std::lock_guard lock(state->mutex);
        const auto process = find_process_state_locked(*state, caller->cpu->mem, fbId);
        if (!process || process->port_slot < 0 || process->port_slot >= static_cast<int>(state->ports.size()) || (!process->registered && !process->owner))
            return not_registered;
        const auto &port = state->ports[process->port_slot];
        if (!port.owner_state)
            return not_registered;
        result = make_process_info(port, *process);
    }
    if (!write_guest_memory(caller->cpu->mem, info.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    return 0;
}

EXPORT(int, sceSharedFbBegin, SceUID fbId, Ptr<SharedFbInfo> info) {
    TRACY_FUNC(sceSharedFbBegin, fbId, info);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    SharedFbInfo input{};
    if (!read_guest_memory(caller->cpu->mem, info.address(), &input, sizeof(input)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    SharedFbInfo result{};
    {
        const std::lock_guard lock(state->mutex);
        const auto process = find_process_state_locked(*state, caller->cpu->mem, fbId);
        if (!process || !process->registered || process->port_slot < 0 || process->port_slot >= static_cast<int>(state->ports.size()))
            return not_registered;
        auto &port = state->ports[process->port_slot];
        if (!port.owner_state)
            return not_registered;
        const bool vsync = input.vsync != 0;
        if (process->vsync != vsync)
            LOG_DEBUG("SharedFb process {} on port {} changed vsync to {}", process->pid, port.index, vsync);
        process->vsync = vsync;
        result = make_process_info(port, *process);
    }
    if (!write_guest_memory(caller->cpu->mem, info.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    return 0;
}

EXPORT(int, sceSharedFbEnd, SceUID fbId) {
    TRACY_FUNC(sceSharedFbEnd, fbId);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    const std::lock_guard lock(state->mutex);
    const auto process = find_process_state_locked(*state, caller->cpu->mem, fbId);
    if (!process || !process->registered || process->owner || process->port_slot < 0 || process->port_slot >= static_cast<int>(state->ports.size()))
        return not_registered;
    const auto &port = state->ports[process->port_slot];
    if (!port.owner_state)
        return not_registered;
    SharedFbUpdateInfo update{};
    std::memcpy(&update, port.info.update.data(), sizeof(update));
    update.base = Ptr<void>(process->buffer);
    if (update.width == 0 && update.height == 0 && update.pitch == 0) {
        constexpr SceInt32 native_width = DEFAULT_RES_WIDTH;
        constexpr SceInt32 native_height = DEFAULT_RES_HEIGHT;
        const uint64_t native_frame_size = uint64_t(native_width) * native_height * sizeof(uint32_t);
        if (native_frame_size > process->buffer_size) {
            LOG_WARN_ONCE("SharedFb process {} has no frame dimensions and its buffer is too small for the native display ({} bytes)",
                process->pid, process->buffer_size);
            return 0;
        }
        update.width = native_width;
        update.height = native_height;
        update.pitch = native_width;
        LOG_WARN_ONCE("SharedFb process {} has no frame dimensions; using native {}x{}",
            process->pid, native_width, native_height);
    }
    if (update.width <= 0 || update.height <= 0 || update.pitch <= 0) {
        LOG_WARN_ONCE("SharedFb process {} ended with incomplete frame info ({}x{}, pitch={})",
            process->pid, update.width, update.height, update.pitch);
        return 0;
    }
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    DisplayFrameInfo frame{};
    frame.base = Ptr<void>(process->buffer);
    frame.pitch = update.pitch;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.image_size = { update.width, update.height };
    frame.owner_pid = *pid;
    try {
        if (!display::capture_software_frame(caller->cpu->mem, frame)) {
            LOG_ERROR("SharedFb process {} could not capture its {}x{} frame (base={}, pitch={})",
                *pid, update.width, update.height, log_hex(update.base.address()), update.pitch);
            return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
        }
        const bool active = display::submit_process_frame(emuenv.display, *pid, std::move(frame), 1);
        LOG_INFO_ONCE("SharedFb process {} published a {}x{} software frame (pitch={}, active={})",
            *pid, update.width, update.height, update.pitch, active);
        if (active)
            emuenv.renderer->should_display = true;
    } catch (const std::bad_alloc &) {
        return RET_ERROR(SCE_DISPLAY_ERROR_NO_PIXEL_DATA);
    }
    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(int, sceSharedFbClose, SceUID fbId) {
    TRACY_FUNC(sceSharedFbClose, fbId);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    Address buffer = 0;
    {
        const std::lock_guard lock(state->mutex);
        const auto process = find_process_state_locked(*state, caller->cpu->mem, fbId);
        if (!process || process->owner)
            return not_registered;
        buffer = process->buffer;
        if (process->port_slot >= 0 && process->port_slot < static_cast<int>(state->ports.size())) {
            auto &port = state->ports[process->port_slot];
            unregister_process(port, process);
        }
        process->registered = false;
        erase_process_state_locked(*state, process);
    }
    if (buffer)
        free(caller->cpu->mem, buffer);
    return 0;
}

EXPORT(int, sceSharedFbDelete, SceUID fbId) {
    TRACY_FUNC(sceSharedFbDelete, fbId);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return permission_denied;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    std::shared_ptr<SharedFbProcessState> process;
    {
        const std::lock_guard lock(state->mutex);
        process = find_process_state_locked(*state, caller->cpu->mem, fbId);
        if (!process || !process->owner || process->pid != identity->pid || process->port_slot < 0 || process->port_slot >= static_cast<int>(state->ports.size()))
            return not_registered;
        auto &port = state->ports[process->port_slot];
        for (auto &child : port.processes) {
            if (child)
                child->registered = false;
            child.reset();
        }
        erase_process_state_locked(*state, process);
        port = SharedFbPort{};
        if (state->current_port_slot == process->port_slot)
            state->current_port_slot = -1;
    }
    return free_shared_fb_buffer(emuenv, caller->cpu->mem, process->buffer, process->block, fbId, thread_id, true);
}

EXPORT(int, sceSharedFbUpdateProcessBegin, SceUID fbId, Ptr<const void> info, Ptr<SceUInt32> processCount) {
    TRACY_FUNC(sceSharedFbUpdateProcessBegin, fbId, info, processCount);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    constexpr SceInt32 invalid_parameter = static_cast<SceInt32>(0x80200007U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return permission_denied;
    if (!info || !processCount)
        return invalid_parameter;
    std::array<std::uint8_t, 64> update{};
    if (!read_guest_memory(caller->cpu->mem, info.address(), update.data(), update.size()))
        return invalid_parameter;
    SceUID active_pid = 0;
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        active_pid = emuenv.display.active_display_pid;
    }
    const auto primary_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    if (!primary_identity || primary_identity->pid == active_pid)
        active_pid = -1;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    const auto owner = find_process_state_locked(*state, caller->cpu->mem, fbId);
    if (!owner || !owner->owner || owner->pid != identity->pid || owner->port_slot < 0 || owner->port_slot >= static_cast<int>(state->ports.size()))
        return not_registered;
    auto &port = state->ports[owner->port_slot];
    if (!port.owner_state)
        return not_registered;
    port.info.update = update;
    SharedFbUpdateInfo update_info{};
    std::memcpy(&update_info, update.data(), sizeof(update_info));
    LOG_INFO_ONCE("SharedFb port {} received frame info: base={}, {}x{}, pitch={}, format={}",
        port.index, log_hex(update_info.base.address()), update_info.width, update_info.height,
        update_info.pitch, update_info.format);
    port.requested_pids.fill(-1);
    if (active_pid > 0)
        port.requested_pids[0] = active_pid;
    port.assigned_pids = port.requested_pids;
    SceUInt32 count = 0;
    for (const auto pid : port.assigned_pids) {
        if (pid > 0 && find_process_slot(port, pid) >= 0)
            ++count;
    }
    if (!write_guest_memory(caller->cpu->mem, processCount.address(), &count, sizeof(count)))
        return invalid_parameter;
    state->current_port_slot = owner->port_slot;
    state->update_index = 0;
    return 0;
}

EXPORT(int, sceSharedFbUpdateProcess) {
    TRACY_FUNC(sceSharedFbUpdateProcess);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    constexpr SceInt32 invalid_state = static_cast<SceInt32>(0x80200006U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return permission_denied;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    if (state->current_port_slot < 0 || state->current_port_slot >= static_cast<int>(state->ports.size()))
        return invalid_state;
    auto &port = state->ports[state->current_port_slot];
    if (!port.owner_state || state->update_index >= port.assigned_pids.size())
        return invalid_state;
    const SceUID pid = port.assigned_pids[state->update_index++];
    if (pid <= 0)
        return not_registered;
    const int process_slot = find_process_slot(port, pid);
    if (process_slot < 0 || !port.processes[process_slot]->registered)
        return not_registered;
    return port.processes[process_slot]->vsync ? 1 : 0;
}

EXPORT(int, sceSharedFbUpdateProcessEnd) {
    TRACY_FUNC(sceSharedFbUpdateProcessEnd);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return permission_denied;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    state->current_port_slot = -1;
    state->update_index = 0;
    return 0;
}

EXPORT(int, sceSharedFbGetRenderingInfo, SceUID pid) {
    TRACY_FUNC(sceSharedFbGetRenderingInfo, pid);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    constexpr SceInt32 not_registered = static_cast<SceInt32>(0x80200004U);
    constexpr SceInt32 not_rendering = static_cast<SceInt32>(0x80200005U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!caller_identity || !caller_identity->is_firmware_app())
        return permission_denied;
    const auto *process_mem = find_process_mem_by_pid(emuenv, pid);
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    if (process_mem) {
        const std::lock_guard lock(state->mutex);
        const auto it = state->processes.find(process_mem);
        if (it != state->processes.end()) {
            for (const auto &process : it->second) {
                if (process->registered && process->pid == pid)
                    return process->vsync ? 0 : not_rendering;
            }
        }
    }

    if (!is_secondary_process_id(emuenv, pid))
        return not_registered;
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        const auto frame = emuenv.display.process_frames.find(pid);
        if (frame == emuenv.display.process_frames.end() || !frame->second.software_pixels)
            return not_rendering;
    }
    LOG_WARN_ONCE("SharedFb process {} has a display frame but no secondary registration; using frame readiness fallback", pid);
    return 0;
}

EXPORT(int, sceSharedFbGetShellRenderPort) {
    TRACY_FUNC(sceSharedFbGetShellRenderPort);
    constexpr SceInt32 permission_denied = static_cast<SceInt32>(0x80010058U);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!caller_identity || !caller_identity->is_firmware_app())
        return permission_denied;
    auto *state = emuenv.kernel.obj_store.get<SharedFbState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    return static_cast<int>(state->shell_render_port);
}

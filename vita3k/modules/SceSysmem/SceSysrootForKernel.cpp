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

#include "SceSysrootForKernel.h"

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <util/tracy.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

TRACY_MODULE_NAME(SceSysrootForKernel);

namespace {

struct KblParam {
    std::uint16_t version;
    std::uint16_t size;
    std::array<std::uint8_t, 0x64> fields_before_reserved2;
    std::uint32_t reserved2;
    std::uint32_t boot_type_indicator_1;
    std::array<std::uint8_t, 0xFC - 0x70> fields_before_magic;
    std::uint32_t magic;
    std::array<std::uint8_t, 0x200 - 0x100> fields_after_magic;
};

static_assert(offsetof(KblParam, boot_type_indicator_1) == 0x6C);
static_assert(offsetof(KblParam, magic) == 0xFC);
static_assert(sizeof(KblParam) == 0x200);

struct ProcessmgrRuntimeOps {
    SceSize size;
    Address callbacks[16];
};

static_assert(sizeof(ProcessmgrRuntimeOps) == 0x44);

struct ProcessmgrSysrootOps {
    SceSize size;
    Address callbacks[7];
};

static_assert(sizeof(ProcessmgrSysrootOps) == 0x20);

struct SysrootRuntimeState {
    std::mutex mutex;
    Address kbl_param = 0;
    Address shared_memory = 0;
    Address module_start2 = 0;
    std::array<Address, 7> processmgr_ops{};
    std::array<Address, 16> processmgr_runtime_ops{};
    std::array<Address, 14> module_private{};
};

constexpr size_t module_start2_index = 7;
constexpr size_t process_debug_suspend_index = 14;

} // namespace

EXPORT(Ptr<const void>, sceKernelSysrootGetKblParam) {
    TRACY_FUNC(sceKernelSysrootGetKblParam);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return {};
    }

    MemState &mem = caller->cpu->mem;
    ObjectStore *const objects = emuenv.kernel.get_process_object_store(mem);
    if (!objects) {
        LOG_ERROR("{}: no process object store for caller", export_name);
        return {};
    }

    const auto state = objects->get_or_create<SysrootRuntimeState>();
    const std::lock_guard lock(state->mutex);
    if (!state->kbl_param) {
        const Address address = alloc_aligned(mem, sizeof(KblParam), "SceSysrootKblParam", alignof(KblParam));
        if (!address) {
            LOG_ERROR("{}: could not allocate KBL parameter block", export_name);
            return {};
        }

        KblParam params{};
        params.version = 1;
        params.size = static_cast<std::uint16_t>(sizeof(params));
        params.magic = 0xCBAC03AA;
        if (!write_guest_memory(mem, address, &params, sizeof(params))) {
            free(mem, address);
            LOG_ERROR("{}: could not initialize KBL parameter block at {}", export_name, log_hex(address));
            return {};
        }
        state->kbl_param = address;
    }

    return Ptr<const void>(state->kbl_param);
}

EXPORT(Ptr<void>, sceKernelSysrootGetSharedMemory) {
    TRACY_FUNC(sceKernelSysrootGetSharedMemory);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return {};
    }

    MemState &mem = caller->cpu->mem;
    ObjectStore *const objects = emuenv.kernel.get_process_object_store(mem);
    if (!objects) {
        LOG_ERROR("{}: no process object store for caller", export_name);
        return {};
    }

    const auto state = objects->get_or_create<SysrootRuntimeState>();
    const std::lock_guard lock(state->mutex);
    if (!state->shared_memory) {
        // Six shared 4-KiB regions plus the page containing the bus-error record.
        constexpr size_t shared_memory_size = 0x7000;
        const Address address = alloc_aligned(mem, shared_memory_size, "SceSysrootSharedMemory", 0x1000);
        if (!address) {
            LOG_ERROR("{}: could not allocate shared-memory block", export_name);
            return {};
        }

        const std::array<std::uint8_t, shared_memory_size> shared_memory{};
        if (!write_guest_memory(mem, address, shared_memory.data(), shared_memory.size())) {
            free(mem, address);
            LOG_ERROR("{}: could not initialize shared-memory block at {}", export_name, log_hex(address));
            return {};
        }
        state->shared_memory = address;
    }

    return Ptr<void>(state->shared_memory);
}

EXPORT(int, SceSysrootForKernel_4F0A4066, SceUID process_id, SceSelfAuthInfo *info) {
    TRACY_FUNC(SceSysrootForKernel_4F0A4066, process_id, info);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (process_id == 0) {
        const auto current_pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!current_pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
        process_id = *current_pid;
    }

    const auto auth_info = emuenv.kernel.get_process_self_auth_info(process_id);
    if (!auth_info) {
        LOG_ERROR("{}: no self-authentication info for PID {}", export_name, process_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
    }

    *info = *auth_info;
    return SCE_KERNEL_OK;
}

EXPORT(int, SceSysrootForKernel_733C243E, Ptr<const void> processmgr_ops) {
    TRACY_FUNC(SceSysrootForKernel_733C243E, processmgr_ops);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    ProcessmgrSysrootOps copied_ops{};
    MemState &mem = caller->cpu->mem;
    if (!processmgr_ops || !read_guest_memory(mem, processmgr_ops.address(), &copied_ops, sizeof(copied_ops)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (copied_ops.size != sizeof(copied_ops))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    ObjectStore *const objects = emuenv.kernel.get_process_object_store(mem);
    if (!objects)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    const auto state = objects->get_or_create<SysrootRuntimeState>();
    const std::lock_guard lock(state->mutex);
    std::copy(std::begin(copied_ops.callbacks), std::end(copied_ops.callbacks), state->processmgr_ops.begin());
    return SCE_KERNEL_OK;
}

EXPORT(int, SceSysrootForKernel_D29BCA77, Ptr<const void> runtime_ops) {
    TRACY_FUNC(SceSysrootForKernel_D29BCA77, runtime_ops);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    ProcessmgrRuntimeOps copied_ops{};
    MemState &mem = caller->cpu->mem;
    if (!runtime_ops || !read_guest_memory(mem, runtime_ops.address(), &copied_ops, sizeof(copied_ops)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (copied_ops.size != sizeof(copied_ops) || !copied_ops.callbacks[module_start2_index])
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    ObjectStore *const objects = emuenv.kernel.get_process_object_store(mem);
    if (!objects)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    const auto state = objects->get_or_create<SysrootRuntimeState>();
    const std::lock_guard lock(state->mutex);
    std::copy(std::begin(copied_ops.callbacks), std::end(copied_ops.callbacks), state->processmgr_runtime_ops.begin());
    state->module_start2 = copied_ops.callbacks[module_start2_index];
    return SCE_KERNEL_OK;
}

EXPORT(int, SceSysrootForKernel_1247A825, SceUID process_id, SceUInt32 process_state) {
    TRACY_FUNC(SceSysrootForKernel_1247A825, process_id, process_state);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    ObjectStore *const objects = emuenv.kernel.get_process_object_store(mem);
    if (!objects)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    const auto state = objects->get<SysrootRuntimeState>();
    if (!state) {
        LOG_ERROR("{}: Processmgr runtime services are not registered", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    Address debug_suspend = 0;
    {
        const std::lock_guard lock(state->mutex);
        debug_suspend = state->processmgr_runtime_ops[process_debug_suspend_index];
    }
    if (!debug_suspend) {
        LOG_ERROR("{}: Processmgr debug-suspend callback is not registered", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    if (!is_valid_addr_len(mem, debug_suspend & ~Address{ 1 }, sizeof(uint16_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto result = caller->call_guest(debug_suspend, { static_cast<uint32_t>(process_id), process_state });
    if (!result) {
        LOG_ERROR("{}: Processmgr debug-suspend callback did not return", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    return static_cast<SceInt32>(*result);
}

EXPORT(int, sceKernelSysrootProcessmgrStart2) {
    TRACY_FUNC(sceKernelSysrootProcessmgrStart2);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    ObjectStore *const objects = emuenv.kernel.get_process_object_store(caller->cpu->mem);
    if (!objects)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    const auto state = objects->get<SysrootRuntimeState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    Address module_start2 = 0;
    {
        const std::lock_guard lock(state->mutex);
        module_start2 = state->module_start2;
    }
    if (!module_start2)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const Address code_address = module_start2 & ~Address{ 1 };
    if (!is_valid_addr_len(caller->cpu->mem, code_address, sizeof(uint16_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const auto result = caller->call_guest(module_start2, {});
    if (!result)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    return static_cast<SceInt32>(*result);
}

EXPORT(void, sceKernelSysrootSetModulePrivate, SceUInt32 index, Ptr<void> data) {
    TRACY_FUNC(sceKernelSysrootSetModulePrivate, index, data);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceKernelSysrootSetModulePrivate called from unknown thread {}", thread_id);
        return;
    }
    ObjectStore *const objects = emuenv.kernel.get_process_object_store(caller->cpu->mem);
    if (!objects) {
        LOG_ERROR("sceKernelSysrootSetModulePrivate called outside a registered process");
        return;
    }
    const auto state = objects->get_or_create<SysrootRuntimeState>();
    if (index >= state->module_private.size()) {
        LOG_ERROR("sceKernelSysrootSetModulePrivate: invalid module-private index {}", index);
        return;
    }

    const std::lock_guard lock(state->mutex);
    state->module_private[index] = data.address();
}

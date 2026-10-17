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

#include <kernel/state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>
#include <rtc/rtc.h>
#include <util/log.h>
#include <util/tracy.h>

#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <unordered_map>

TRACY_MODULE_NAME(SceKernelSuspendForDriver);

struct SysEventHandler {
    SceUID process_id;
    Address callback;
    Address argument;
};

struct SuspendPowerCallbacks {
    SceSize size;
    std::array<Address, 13> callbacks;
};

static_assert(sizeof(SuspendPowerCallbacks) == 0x38);

struct SuspendPowerProcessState {
    std::array<Address, 13> callbacks{};
    SceInt32 early_lock_count = 0;
    bool callbacks_registered = false;
};

struct SuspendPowerRuntimeState {
    std::mutex mutex;
    std::unordered_map<const MemState *, SuspendPowerProcessState> processes;
};

std::mutex sys_event_mutex;
std::unordered_map<SceUID, SysEventHandler> sys_event_handlers;
std::atomic<SceUID> next_sys_event_uid{ 0x70000000 };

static SceInt32 invoke_power_callback(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, size_t callback_index, SceUInt32 kind, int early_lock_delta = 0) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    auto *state = emuenv.kernel.obj_store.get<SuspendPowerRuntimeState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    MemState &mem = caller->cpu->mem;
    Address callback;
    {
        const std::lock_guard lock(state->mutex);
        auto &process = state->processes[&mem];
        if (!process.callbacks_registered) {
            if (early_lock_delta > 0 && process.early_lock_count < std::numeric_limits<SceInt32>::max())
                ++process.early_lock_count;
            else if (early_lock_delta < 0 && process.early_lock_count > 0)
                --process.early_lock_count;
            return SCE_KERNEL_OK;
        }
        callback = process.callbacks[callback_index];
    }

    if (!callback) {
        LOG_ERROR("Power suspend callback slot {} is null", callback_index);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const auto result = caller->call_guest(callback, { kind });
    if (!result) {
        LOG_ERROR("Power suspend callback slot {} could not be completed", callback_index);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    return static_cast<SceInt32>(*result);
}

LIBRARY_INIT(SceKernelSuspendForDriver) {
    emuenv.kernel.obj_store.create<SuspendPowerRuntimeState>();
}

namespace sce_kernel_suspend {
void release_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<SuspendPowerRuntimeState>();
    if (!state)
        return;
    const std::lock_guard lock(state->mutex);
    state->processes.erase(&mem);
}
} // namespace sce_kernel_suspend

// Vita3K does not model system-wide suspension, so these driver hooks succeed without state changes.
EXPORT(int, SceKernelSuspendForDriver_4DF40893, SceInt32 state) {
    TRACY_FUNC(SceKernelSuspendForDriver_4DF40893, state);
    return invoke_power_callback(emuenv, export_name, thread_id, 0, static_cast<SceUInt32>(state), 1);
}

EXPORT(int, SceKernelSuspendForDriver_2BB92967, SceInt32 state) {
    TRACY_FUNC(SceKernelSuspendForDriver_2BB92967, state);
    return invoke_power_callback(emuenv, export_name, thread_id, 1, static_cast<SceUInt32>(state), -1);
}

EXPORT(int, SceKernelSuspendForDriver_250ACD90, Ptr<const void> callbacks) {
    TRACY_FUNC(SceKernelSuspendForDriver_250ACD90, callbacks);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    SuspendPowerCallbacks copied_callbacks{};
    MemState &mem = caller->cpu->mem;
    if (!callbacks || !read_guest_memory(mem, callbacks.address(), &copied_callbacks, sizeof(copied_callbacks)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (copied_callbacks.size != sizeof(copied_callbacks))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    auto *state = emuenv.kernel.obj_store.get<SuspendPowerRuntimeState>();
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    auto &process = state->processes[&mem];
    process.callbacks = copied_callbacks.callbacks;
    process.callbacks_registered = true;
    return process.early_lock_count;
}

EXPORT(int, SceKernelSuspendForDriver_254525F8, SceUInt32 kind) {
    TRACY_FUNC(SceKernelSuspendForDriver_254525F8, kind);
    return invoke_power_callback(emuenv, export_name, thread_id, 2, kind);
}

EXPORT(int, SceKernelSuspendForDriver_230495ED, SceUInt32 kind) {
    TRACY_FUNC(SceKernelSuspendForDriver_230495ED, kind);
    return invoke_power_callback(emuenv, export_name, thread_id, 3, kind);
}

EXPORT(int, ksceKernelPowerTick, SceKernelPowerTickType type) {
    TRACY_FUNC(ksceKernelPowerTick, static_cast<int>(type));
    return SCE_KERNEL_OK;
}

EXPORT(SceUID, sceKernelRegisterSysEventHandler, Ptr<const char> name, Ptr<void> handler, Ptr<void> argument) {
    TRACY_FUNC(sceKernelRegisterSysEventHandler, name, handler, argument);
    if (!name || !handler)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const SceUID uid = next_sys_event_uid.fetch_add(1);
    {
        const std::lock_guard lock(sys_event_mutex);
        sys_event_handlers.emplace(uid, SysEventHandler{ *process_id, handler.address(), argument.address() });
    }
    LOG_WARN("System event handler {} registered; event dispatch is not emulated", uid);
    return uid;
}

EXPORT(int, sceKernelUnregisterSysEventHandler, SceUID uid) {
    TRACY_FUNC(sceKernelUnregisterSysEventHandler, uid);
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::lock_guard lock(sys_event_mutex);
    const auto handler = sys_event_handlers.find(uid);
    if (handler == sys_event_handlers.end() || handler->second.process_id != *process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
    sys_event_handlers.erase(handler);
    return 0;
}

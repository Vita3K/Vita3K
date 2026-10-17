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
#include <module/module.h>
#include <util/log.h>
#include <util/tracy.h>

#include <atomic>
#include <mutex>
#include <unordered_map>

TRACY_MODULE_NAME(SceKernelSuspendForDriver);

namespace {

struct SysEventHandler {
    SceUID process_id;
    Address callback;
    Address argument;
};

std::mutex sys_event_mutex;
std::unordered_map<SceUID, SysEventHandler> sys_event_handlers;
std::atomic<SceUID> next_sys_event_uid{ 0x70000000 };

} // namespace

// Vita3K does not model system-wide suspension, so these driver hooks succeed without state changes.
EXPORT(int, SceKernelSuspendForDriver_4DF40893, SceInt32 state) {
    TRACY_FUNC(SceKernelSuspendForDriver_4DF40893, state);
    return 0;
}

EXPORT(int, SceKernelSuspendForDriver_2BB92967, SceInt32 state) {
    TRACY_FUNC(SceKernelSuspendForDriver_2BB92967, state);
    return 0;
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

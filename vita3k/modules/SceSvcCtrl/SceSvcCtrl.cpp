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

#include <module/module.h>

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>

#include <atomic>
#include <memory>

#include <util/tracy.h>

TRACY_MODULE_NAME(SceSvcCtrl);

namespace {
enum : SceInt32 {
    SVC_CTRL_STATE_IDLE = 0,
    SVC_CTRL_STATE_ACTIVE_1 = 1,
    SVC_CTRL_STATE_ACTIVE_2 = 2,
    SVC_CTRL_ERROR_INVALID_STATE = static_cast<SceInt32>(0x80102100u),
    SVC_CTRL_ERROR_ACTIVE_2 = static_cast<SceInt32>(0x80102110u),
    SVC_CTRL_ERROR_ACTIVE_1 = static_cast<SceInt32>(0x80102111u),
    SVC_CTRL_ERROR_UNKNOWN_STATE = static_cast<SceInt32>(0x801021FFu),
};

struct SvcCtrlProcessState {
    std::atomic<SceInt32> state{ SVC_CTRL_STATE_IDLE };
};

SceInt32 get_process_state(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, std::shared_ptr<SvcCtrlProcessState> &state) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    ObjectStore *store = emuenv.kernel.get_process_object_store(caller->cpu->mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    state = store->get_or_create<SvcCtrlProcessState>();
    return SCE_KERNEL_OK;
}

SceInt32 compare_exchange_state(SvcCtrlProcessState &state, SceInt32 expected, SceInt32 desired) {
    state.state.compare_exchange_strong(expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    return expected;
}
} // namespace

EXPORT(SceInt32, SceSvcCtrl_077F8AF1) {
    TRACY_FUNC(SceSvcCtrl_077F8AF1);
    std::shared_ptr<SvcCtrlProcessState> state;
    if (const SceInt32 result = get_process_state(emuenv, thread_id, export_name, state); result < 0)
        return result;

    if (compare_exchange_state(*state, SVC_CTRL_STATE_ACTIVE_1, SVC_CTRL_STATE_IDLE) != SVC_CTRL_STATE_ACTIVE_1)
        return SVC_CTRL_ERROR_INVALID_STATE;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, SceSvcCtrl_8BEB8B7C) {
    TRACY_FUNC(SceSvcCtrl_8BEB8B7C);
    std::shared_ptr<SvcCtrlProcessState> state;
    if (const SceInt32 result = get_process_state(emuenv, thread_id, export_name, state); result < 0)
        return result;

    switch (compare_exchange_state(*state, SVC_CTRL_STATE_IDLE, SVC_CTRL_STATE_ACTIVE_1)) {
    case SVC_CTRL_STATE_IDLE:
    case SVC_CTRL_STATE_ACTIVE_1:
        return SCE_KERNEL_OK;
    case SVC_CTRL_STATE_ACTIVE_2:
        return SVC_CTRL_ERROR_ACTIVE_2;
    default:
        return SVC_CTRL_ERROR_UNKNOWN_STATE;
    }
}

EXPORT(SceInt32, SceSvcCtrl_683998F2) {
    TRACY_FUNC(SceSvcCtrl_683998F2);
    std::shared_ptr<SvcCtrlProcessState> state;
    if (const SceInt32 result = get_process_state(emuenv, thread_id, export_name, state); result < 0)
        return result;

    switch (compare_exchange_state(*state, SVC_CTRL_STATE_IDLE, SVC_CTRL_STATE_ACTIVE_2)) {
    case SVC_CTRL_STATE_IDLE:
        return SCE_KERNEL_OK;
    case SVC_CTRL_STATE_ACTIVE_1:
        return SVC_CTRL_ERROR_ACTIVE_1;
    case SVC_CTRL_STATE_ACTIVE_2:
        return SVC_CTRL_ERROR_INVALID_STATE;
    default:
        return SVC_CTRL_ERROR_UNKNOWN_STATE;
    }
}

EXPORT(SceInt32, SceSvcCtrl_B21BE499) {
    TRACY_FUNC(SceSvcCtrl_B21BE499);
    std::shared_ptr<SvcCtrlProcessState> state;
    if (const SceInt32 result = get_process_state(emuenv, thread_id, export_name, state); result < 0)
        return result;

    const SceInt32 previous = compare_exchange_state(*state, SVC_CTRL_STATE_ACTIVE_2, SVC_CTRL_STATE_IDLE);
    if (previous == SVC_CTRL_STATE_ACTIVE_2)
        return SCE_KERNEL_OK;
    if (previous == SVC_CTRL_STATE_ACTIVE_1 || previous == SVC_CTRL_STATE_ACTIVE_2)
        return SVC_CTRL_ERROR_INVALID_STATE;
    return SVC_CTRL_ERROR_UNKNOWN_STATE;
}

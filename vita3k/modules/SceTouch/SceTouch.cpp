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

#include "../SceSblACMgr/SceSblACMgrForDriver.h"

#include <kernel/state.h>
#include <mem/functions.h>
#include <touch/functions.h>
#include <touch/state.h>
#include <touch/touch.h>
#include <util/log.h>
#include <util/tracy.h>

#include <mutex>

TRACY_MODULE_NAME(SceTouch);

LIBRARY_INIT(SceTouch) {
    emuenv.kernel.obj_store.create<TouchProcessStateRegistry>();
}

namespace sce_touch {
void release_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    const auto process = state->process_states.find(&mem);
    if (process == state->process_states.end())
        return;
    state->processes.erase(process->second);
    state->process_states.erase(process);
}
} // namespace sce_touch

template <>
std::string to_debug_str<SceTouchSamplingState>(const MemState &mem, SceTouchSamplingState type) {
    switch (type) {
    case SCE_TOUCH_SAMPLING_STATE_STOP:
        return "SCE_TOUCH_SAMPLING_STATE_STOP";
    case SCE_TOUCH_SAMPLING_STATE_START:
        return "SCE_TOUCH_SAMPLING_STATE_START";
    }
    return std::to_string(type);
}

namespace {
constexpr SceUInt32 TOUCH_REGION_COUNT = 8;

bool is_valid_touch_region(SceUInt32 port, const TouchRegionRect &rect) {
    const int min_y = port == SCE_TOUCH_PORT_BACK ? 108 : 0;
    const int max_y = port == SCE_TOUCH_PORT_BACK ? 889 : 1087;
    const int right = static_cast<int>(rect.x) + rect.width;
    const int bottom = static_cast<int>(rect.y) + rect.height;
    return rect.x >= 0 && rect.y >= min_y && rect.width > 0 && rect.height > 0
        && right <= 1920 && bottom <= max_y + 1;
}

int touch_get_region(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 port, Ptr<SceTouchData> pData, SceUInt32 nBufs, SceUInt32 region_mask, bool is_peek) {
    if (port >= SCE_TOUCH_PORT_MAX_NUM || !pData || nBufs == 0 || nBufs > MAX_TOUCH_BUFFER_SAVED || (region_mask & 0xFFFFFF00u))
        return static_cast<int>(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = caller->cpu->mem;
    const size_t size = sizeof(SceTouchData) * nBufs;
    if (!is_valid_addr_len(mem, pData.address(), size))
        return static_cast<int>(SCE_TOUCH_ERROR_INVALID_ARG);
    auto *output = pData.get(mem);
    if (!output)
        return static_cast<int>(SCE_TOUCH_ERROR_INVALID_ARG);
    const int result = touch_get(thread_id, emuenv, port, output, nBufs, is_peek, region_mask);
    return result;
}
} // namespace

EXPORT(int, sceTouchActivateRegion, SceUInt32 port, SceUInt32 region, SceUInt32 enable) {
    TRACY_FUNC(sceTouchActivateRegion, port, region, enable);
    if (port >= SCE_TOUCH_PORT_MAX_NUM || region >= TOUCH_REGION_COUNT || enable > 1)
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    state->process_states[&caller->cpu->mem] = *pid;
    auto &region_state = state->processes[*pid].regions[port][region];
    region_state.active = enable != 0;
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchClearRegion, SceUInt32 port, SceUInt32 region) {
    TRACY_FUNC(sceTouchClearRegion, port, region);
    if (port >= SCE_TOUCH_PORT_MAX_NUM || region >= TOUCH_REGION_COUNT)
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    state->process_states[&caller->cpu->mem] = *pid;
    state->processes[*pid].regions[port][region] = {};
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchDisableTouchForce, SceUInt32 port) {
    TRACY_FUNC(sceTouchDisableTouchForce, port);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    touch_set_force_mode(emuenv.touch, port, false);
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchDisableTouchForceExt) {
    TRACY_FUNC(sceTouchDisableTouchForceExt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchEnableIdleTimerCancelSetting) {
    TRACY_FUNC(sceTouchEnableIdleTimerCancelSetting);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchEnableTouchForce, SceUInt32 port) {
    TRACY_FUNC(sceTouchEnableTouchForce, port);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    touch_set_force_mode(emuenv.touch, port, true);
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchEnableTouchForceExt) {
    TRACY_FUNC(sceTouchEnableTouchForceExt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchGetDeviceInfo) {
    TRACY_FUNC(sceTouchGetDeviceInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchGetPanelInfo, SceUInt32 port, SceTouchPanelInfo *pPanelInfo) {
    TRACY_FUNC(sceTouchGetPanelInfo, port, pPanelInfo);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pPanelInfo == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    // Active Area
    pPanelInfo->minAaX = 0;
    pPanelInfo->minAaY = 0;
    pPanelInfo->maxAaX = 1919;
    pPanelInfo->maxAaY = 1087;

    // Display
    pPanelInfo->minDispX = 0;
    pPanelInfo->minDispY = 0;
    pPanelInfo->maxDispX = 1919;
    pPanelInfo->maxDispY = 1087;

    // Force
    pPanelInfo->minForce = 1;
    pPanelInfo->maxForce = 128;

    if (port == SCE_TOUCH_PORT_BACK) {
        pPanelInfo->minAaY = 108;
        pPanelInfo->maxAaY = 889;
    }

    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchGetPixelDensity, float *p1, float *p2) {
    TRACY_FUNC(sceTouchGetPixelDensity, p1, p2);
    if (p1 == nullptr || p2 == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    // This function can return one of two set of values depending on the output of GetHardwareInfo NID 0xCBD6D8BC
    // for now this value is hardcoded until the function is implemented
    int hardware_info = 0x30;

    if (hardware_info == 0x30 || hardware_info == 0x31) {
        *p1 = 22.0f;
        *p2 = 22.0f;
    } else {
        *p1 = 17.54f;
        *p2 = 17.54f;
    }

    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchGetPixelDensity2, float *p1, float *p2, float *p3, float *p4) {
    TRACY_FUNC(sceTouchGetPixelDensity2, p1, p2, p3, p4);
    if (p1 == nullptr || p2 == nullptr || p3 == nullptr || p4 == nullptr) {
        return SCE_TOUCH_ERROR_INVALID_ARG;
    }

    // This function can return one of two set of values depending on the output of GetHardwareInfo NID 0xCBD6D8BC
    // for now this value is hardcoded until the function is implemented
    int hardware_info = 0x30;

    if (hardware_info == 0x30 || hardware_info == 0x31) {
        *p1 = 22.0f;
        *p2 = 22.0f;
        *p3 = 22.0f;
        *p4 = 22.0f;
    } else {
        *p1 = 17.54f;
        *p2 = 17.54f;
        *p3 = 17.54f;
        *p4 = 17.54f;
    }

    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchGetProcessInfo) {
    TRACY_FUNC(sceTouchGetProcessInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchGetSamplingState, SceUInt32 port, SceTouchSamplingState *pState) {
    TRACY_FUNC(sceTouchGetSamplingState, port, pState);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pState == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    const auto process = state->processes.find(*pid);
    *pState = process == state->processes.end() ? SCE_TOUCH_SAMPLING_STATE_STOP : process->second.sampling[port];
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchGetSamplingStateExt) {
    TRACY_FUNC(sceTouchGetSamplingStateExt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTouchPeek, SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    TRACY_FUNC(sceTouchPeek, port, pData, nBufs);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pData == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (nBufs > MAX_TOUCH_BUFFER_SAVED) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    return touch_get(thread_id, emuenv, port, pData, nBufs, true, 1);
}

EXPORT(int, sceTouchPeek2, SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    TRACY_FUNC(sceTouchPeek2, port, pData, nBufs);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pData == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (nBufs > MAX_TOUCH_BUFFER_SAVED) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    return touch_get(thread_id, emuenv, port, pData, nBufs, true, 1);
}

EXPORT(int, sceTouchPeekRegion, SceUInt32 port, Ptr<SceTouchData> pData, SceUInt32 nBufs, SceUInt32 region_mask) {
    TRACY_FUNC(sceTouchPeekRegion, port, pData, nBufs, region_mask);
    return touch_get_region(emuenv, thread_id, port, pData, nBufs, region_mask, true);
}

EXPORT(int, sceTouchPeekRegionExt, SceUInt32 port, Ptr<SceTouchData> pData, SceUInt32 nBufs, SceUInt32 region_mask) {
    TRACY_FUNC(sceTouchPeekRegionExt, port, pData, nBufs, region_mask);
    return touch_get_region(emuenv, thread_id, port, pData, nBufs, region_mask, true);
}

EXPORT(int, sceTouchRead, SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    TRACY_FUNC(sceTouchRead, port, pData, nBufs);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pData == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (nBufs > MAX_TOUCH_BUFFER_SAVED) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    return touch_get(thread_id, emuenv, port, pData, nBufs, false, 1);
}

EXPORT(int, sceTouchRead2, SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    TRACY_FUNC(sceTouchRead2, port, pData, nBufs);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (pData == nullptr) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (nBufs > MAX_TOUCH_BUFFER_SAVED) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }

    return touch_get(thread_id, emuenv, port, pData, nBufs, false, 1);
}

EXPORT(int, sceTouchReadRegion, SceUInt32 port, Ptr<SceTouchData> pData, SceUInt32 nBufs, SceUInt32 region_mask) {
    TRACY_FUNC(sceTouchReadRegion, port, pData, nBufs, region_mask);
    return touch_get_region(emuenv, thread_id, port, pData, nBufs, region_mask, false);
}

EXPORT(int, sceTouchReadRegionExt, SceUInt32 port, Ptr<SceTouchData> pData, SceUInt32 nBufs, SceUInt32 region_mask) {
    TRACY_FUNC(sceTouchReadRegionExt, port, pData, nBufs, region_mask);
    return touch_get_region(emuenv, thread_id, port, pData, nBufs, region_mask, false);
}

EXPORT(int, sceTouchSetProcessPrivilege, SceUInt32 privilege) {
    TRACY_FUNC(sceTouchSetProcessPrivilege, privilege);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
        return RET_ERROR(SCE_TOUCH_ERROR_PRIV_REQUIRED);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    state->process_states[&thread->cpu->mem] = *pid;
    state->processes[*pid].privilege = privilege;
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchSetRegion, SceUInt32 port, SceUInt32 region, Ptr<TouchRegionRect> pRect, SceUInt32 attr) {
    TRACY_FUNC(sceTouchSetRegion, port, region, pRect, attr);
    if (port >= SCE_TOUCH_PORT_MAX_NUM || region >= TOUCH_REGION_COUNT || !pRect)
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, pRect.address(), sizeof(TouchRegionRect)))
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto *rect = pRect.get(mem);
    if (!rect || !is_valid_touch_region(port, *rect))
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    state->process_states[&mem] = *pid;
    auto &region_state = state->processes[*pid].regions[port][region];
    region_state.rect = *rect;
    region_state.attr = attr;
    region_state.active = true;
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchSetRegionAttr, SceUInt32 port, SceUInt32 region, SceUInt32 attr) {
    TRACY_FUNC(sceTouchSetRegionAttr, port, region, attr);
    if (port >= SCE_TOUCH_PORT_MAX_NUM || region >= TOUCH_REGION_COUNT)
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(state->mutex);
    state->process_states[&caller->cpu->mem] = *pid;
    state->processes[*pid].regions[port][region].attr = attr;
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchSetSamplingState, SceUInt32 port, SceTouchSamplingState state) {
    TRACY_FUNC(sceTouchSetSamplingState, port, state);
    if (port >= SCE_TOUCH_PORT_MAX_NUM) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    if (state != SCE_TOUCH_SAMPLING_STATE_STOP && state != SCE_TOUCH_SAMPLING_STATE_START) {
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *process_state = emuenv.kernel.obj_store.get<TouchProcessStateRegistry>();
    const std::lock_guard lock(process_state->mutex);
    process_state->process_states[&thread->cpu->mem] = *pid;
    process_state->processes[*pid].sampling[port] = state;
    return SCE_TOUCH_OK;
}

EXPORT(int, sceTouchSetSamplingStateExt) {
    TRACY_FUNC(sceTouchSetSamplingStateExt);
    return UNIMPLEMENTED();
}

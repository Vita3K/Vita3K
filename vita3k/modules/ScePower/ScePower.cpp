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

#include "ScePower.h"
#include <module/module.h>

#include <ctrl/state.h>
#include <display/state.h>
#include <kernel/callback.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <modules/module_parent.h>
#include <util/tracy.h>
#include <util/types.h>

#include <SDL3/SDL_power.h>

#include <climits>

#define LOW_BATTERY_PERCENT 10

TRACY_MODULE_NAME(ScePower);

enum ScePowerErrorCode {
    SCE_POWER_ERROR_INVALID_VALUE = 0x802B0000,
    SCE_POWER_ERROR_ALREADY_REGISTERED = 0x802B0001,
    SCE_POWER_ERROR_CALLBACK_NOT_REGISTERED = 0x802B0002,
    SCE_POWER_ERROR_CANT_SUSPEND = 0x802B0003,
    SCE_POWER_ERROR_NO_BATTERY = 0x802B0100,
    SCE_POWER_ERROR_DETECTING = 0x802B0101
};

enum ScePowerRequest : uint32_t {
    SCE_POWER_REQUEST_NONE = 0,
    SCE_POWER_REQUEST_STANDBY = 1
};

enum ScePowerBatteryRemainLevel {
    SCE_POWER_BATTERY_REMAIN_LEVEL_INVALID = 0,
    SCE_POWER_BATTERY_REMAIN_LEVEL_0_25_PERCENTS = 1,
    SCE_POWER_BATTERY_REMAIN_LEVEL_25_50_PERCENTS = 2,
    SCE_POWER_BATTERY_REMAIN_LEVEL_50_75_PERCENTS = 3,
    SCE_POWER_BATTERY_REMAIN_LEVEL_75_100_PERCENTS = 4
};

static bool is_firmware_caller(EmuEnvState &emuenv, SceUID thread_id) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return false;

    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    return identity && identity->is_firmware_app();
}

static void request_frontend_standby(EmuEnvState &emuenv, SceUID thread_id) {
    if (is_firmware_caller(emuenv, thread_id))
        emuenv.power_pending_request.store(SCE_POWER_REQUEST_STANDBY, std::memory_order_release);
}

static void request_display_power_state(EmuEnvState &emuenv, SceUID thread_id, bool display_off) {
    if (is_firmware_caller(emuenv, thread_id))
        emuenv.display.power_display_off.store(display_off, std::memory_order_release);
}

EXPORT(int, scePowerBatteryUpdateInfo) {
    TRACY_FUNC(scePowerBatteryUpdateInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerCancelRequest) {
    TRACY_FUNC(scePowerCancelRequest);
    return static_cast<int>(emuenv.power_button_request.exchange(0, std::memory_order_acq_rel));
}

EXPORT(int, scePowerGetArmClockFrequency) {
    TRACY_FUNC(scePowerGetArmClockFrequency);
    return 444;
}

EXPORT(int, scePowerGetBatteryChargingStatus) {
    TRACY_FUNC(scePowerGetBatteryChargingStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryCycleCount) {
    TRACY_FUNC(scePowerGetBatteryCycleCount);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryElec) {
    TRACY_FUNC(scePowerGetBatteryElec);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryFullCapacity) {
    TRACY_FUNC(scePowerGetBatteryFullCapacity);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryLifePercent) {
    TRACY_FUNC(scePowerGetBatteryLifePercent);
    int res;
    SDL_GetPowerInfo(nullptr, &res);
    if (res == -1) {
        return 100;
    }
    return res;
}

EXPORT(int, scePowerGetBatteryLifeTime) {
    TRACY_FUNC(scePowerGetBatteryLifeTime);
    int res;
    SDL_GetPowerInfo(&res, nullptr);
    if (res == -1) {
        return INT_MAX;
    }
    return res;
}

EXPORT(int, scePowerGetBatteryRemainCapacity) {
    TRACY_FUNC(scePowerGetBatteryRemainCapacity);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryRemainLevel) {
    TRACY_FUNC(scePowerGetBatteryRemainLevel);
    int res;
    SDL_GetPowerInfo(nullptr, &res);
    if (res >= 0) {
        if (res <= 25)
            return SCE_POWER_BATTERY_REMAIN_LEVEL_0_25_PERCENTS;
        else if (res <= 50)
            return SCE_POWER_BATTERY_REMAIN_LEVEL_25_50_PERCENTS;
        else if (res <= 75)
            return SCE_POWER_BATTERY_REMAIN_LEVEL_50_75_PERCENTS;
    }

    return SCE_POWER_BATTERY_REMAIN_LEVEL_75_100_PERCENTS;
}

EXPORT(int, scePowerGetBatteryRemainMaxLevel) {
    TRACY_FUNC(scePowerGetBatteryRemainMaxLevel);
    return SCE_POWER_BATTERY_REMAIN_LEVEL_75_100_PERCENTS;
}

EXPORT(int, scePowerGetBatterySOH) {
    TRACY_FUNC(scePowerGetBatterySOH);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryTemp) {
    TRACY_FUNC(scePowerGetBatteryTemp);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBatteryVolt) {
    TRACY_FUNC(scePowerGetBatteryVolt);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetBusClockFrequency) {
    TRACY_FUNC(scePowerGetBusClockFrequency);
    return 222;
}

EXPORT(int, scePowerGetCaseTemp) {
    TRACY_FUNC(scePowerGetCaseTemp);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerGetGpuClockFrequency) {
    TRACY_FUNC(scePowerGetGpuClockFrequency);
    return 222;
}

EXPORT(int, scePowerGetGpuXbarClockFrequency) {
    TRACY_FUNC(scePowerGetGpuXbarClockFrequency);
    return 166;
}

EXPORT(int, scePowerGetUsingWireless) {
    TRACY_FUNC(scePowerGetUsingWireless);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerIsBatteryCharging) {
    TRACY_FUNC(scePowerIsBatteryCharging);
    SDL_PowerState info = SDL_GetPowerInfo(nullptr, nullptr);
    return (info == SDL_POWERSTATE_CHARGING);
}

EXPORT(int, scePowerIsBatteryExist) {
    TRACY_FUNC(scePowerIsBatteryExist);
    SDL_PowerState info = SDL_GetPowerInfo(nullptr, nullptr);
    return (info != SDL_POWERSTATE_NO_BATTERY);
}

EXPORT(int, scePowerIsLowBattery) {
    TRACY_FUNC(scePowerIsLowBattery);
    int res;
    SDL_GetPowerInfo(nullptr, &res);
    if (res <= LOW_BATTERY_PERCENT) {
        return SCE_TRUE;
    }
    return SCE_FALSE;
}

EXPORT(int, scePowerIsLowBatteryInhibitUpdateDownload) {
    TRACY_FUNC(scePowerIsLowBatteryInhibitUpdateDownload);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerIsLowBatteryInhibitUpdateReboot) {
    TRACY_FUNC(scePowerIsLowBatteryInhibitUpdateReboot);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerIsPowerOnline) {
    TRACY_FUNC(scePowerIsPowerOnline);
    SDL_PowerState info = SDL_GetPowerInfo(nullptr, nullptr);
    return ((info != SDL_POWERSTATE_UNKNOWN) && (info != SDL_POWERSTATE_ON_BATTERY));
}

EXPORT(int, scePowerIsRequest) {
    TRACY_FUNC(scePowerIsRequest);
    const auto button_request = emuenv.power_button_request.load(std::memory_order_acquire);
    const auto pending_request = emuenv.power_pending_request.load(std::memory_order_acquire);
    return (button_request | pending_request) != SCE_POWER_REQUEST_NONE;
}

EXPORT(int, scePowerIsSuspendRequired) {
    TRACY_FUNC(scePowerIsSuspendRequired);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerRegisterCallback, SceUID callback_id) {
    TRACY_FUNC(scePowerRegisterCallback, callback_id);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto callback = emuenv.kernel.objects.find<Callback>(callback_id);
    const auto owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
    if (!caller || !owner || &caller->cpu->mem != &owner->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity) {
        LOG_ERROR("Cannot register Power callback {} without a process identity", callback_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const std::lock_guard lock(emuenv.ctrl.power_callback_mutex);
    if (!emuenv.ctrl.power_callbacks.emplace(callback_id, identity->is_firmware_app()).second)
        return RET_ERROR(SCE_POWER_ERROR_ALREADY_REGISTERED);
    LOG_WARN_ONCE("Power callbacks currently support PS button events only; battery and suspend notifications are not implemented");
    LOG_DEBUG("Registered Power callback {} for process {}", callback_id, identity->pid);
    return 0;
}

EXPORT(int, ScePowerForDriver_0856FD0A, Ptr<void> callback, Ptr<void> argument) {
    TRACY_FUNC(ScePowerForDriver_0856FD0A, callback, argument);
    if (!register_driver_callback(emuenv, thread_id, 0x0856FD0A, callback, argument))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, scePowerRequestColdReset) {
    TRACY_FUNC(scePowerRequestColdReset);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (caller && caller->cpu) {
        const Address lr = caller->cpu->get_lr();
        const auto mod = emuenv.kernel.find_module_by_addr(caller->cpu->mem, lr);
        LOG_WARN("Cold reset requested by thread '{}' ({}): PC {}, LR {}, module {}",
            caller->name, thread_id, log_hex(caller->cpu->get_pc()), log_hex(lr),
            mod ? mod->info.module_name : "<unknown>");
    }
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerRequestDisplayOff) {
    TRACY_FUNC(scePowerRequestDisplayOff);
    request_display_power_state(emuenv, thread_id, true);
    return 0;
}

EXPORT(int, scePowerRequestDisplayOn) {
    TRACY_FUNC(scePowerRequestDisplayOn);
    request_display_power_state(emuenv, thread_id, false);
    return 0;
}

EXPORT(int, scePowerRequestStandby) {
    TRACY_FUNC(scePowerRequestStandby);
    request_frontend_standby(emuenv, thread_id);
    return 0;
}

EXPORT(int, scePowerRequestSuspend) {
    TRACY_FUNC(scePowerRequestSuspend);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerSetArmClockFrequency, int freq) {
    TRACY_FUNC(scePowerSetArmClockFrequency, freq);
    if (freq < 0) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerSetBusClockFrequency, int freq) {
    TRACY_FUNC(scePowerSetBusClockFrequency, freq);
    if (freq < 0) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerSetConfigurationMode, int mode) {
    TRACY_FUNC(scePowerSetConfigurationMode, mode);
    if (mode != 0x80 && mode != 0x800 && mode != 0x10880) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerSetGpuClockFrequency, int freq) {
    TRACY_FUNC(scePowerSetGpuClockFrequency, freq);
    if (freq < 0) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerSetGpuXbarClockFrequency, int freq) {
    TRACY_FUNC(scePowerSetGpuXbarClockFrequency, freq);
    if (freq < 0) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerSetIdleTimerCount) {
    TRACY_FUNC(scePowerSetIdleTimerCount);
    return UNIMPLEMENTED();
}

EXPORT(int, scePowerSetUsingWireless, SceBool enabled) {
    TRACY_FUNC(scePowerSetUsingWireless, enabled);
    if (enabled != SCE_TRUE && enabled != SCE_FALSE) {
        return SCE_POWER_ERROR_INVALID_VALUE;
    }
    return 0;
}

EXPORT(int, scePowerUnregisterCallback, SceUID callback_id) {
    TRACY_FUNC(scePowerUnregisterCallback, callback_id);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto callback = emuenv.kernel.objects.find<Callback>(callback_id);
    const auto owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
    if (!caller || !owner || &caller->cpu->mem != &owner->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const std::lock_guard lock(emuenv.ctrl.power_callback_mutex);
    if (!emuenv.ctrl.power_callbacks.erase(callback_id))
        return RET_ERROR(SCE_POWER_ERROR_CALLBACK_NOT_REGISTERED);
    return 0;
}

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

#include "SceRtc.h"

#include <emuenv/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <rtc/rtc.h>
#include <util/tracy.h>

#include <util/safe_time.h>

#include <chrono>
#include <ctime>

TRACY_MODULE_NAME(SceRtc);

static int64_t rtc_local_time_offset_seconds(EmuEnvState &emuenv) {
    {
        std::lock_guard lock(emuenv.rtc_config_mutex);
        if (emuenv.rtc_config_initialized)
            return (static_cast<int64_t>(emuenv.rtc_timezone_minutes) + static_cast<int64_t>(emuenv.rtc_daylight_saving_minutes)) * 60;
    }

    const std::time_t now = std::time(nullptr);
    tm local_tm = {};
    tm gmt_tm = {};
    SAFE_LOCALTIME(&now, &local_tm);
    SAFE_GMTIME(&now, &gmt_tm);
    return std::mktime(&local_tm) - std::mktime(&gmt_tm);
}

static void set_emulated_network_tick(SceRtcTick *tick, uint64_t base_tick) {
    // Syscon's separate auxiliary network tick stores are not emulated.
    tick->tick = rtc_get_ticks(base_tick);
}

EXPORT(int, _sceRtcConvertLocalTimeToUtc, Ptr<const SceRtcTick> pLocalTime, Ptr<SceRtcTick> pUtc) {
    TRACY_FUNC(_sceRtcConvertLocalTimeToUtc, pLocalTime, pUtc);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!pUtc.valid(caller->cpu->mem) || !pLocalTime.valid(caller->cpu->mem)) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    auto *local_time = pLocalTime.get(caller->cpu->mem);
    auto *utc = pUtc.get(caller->cpu->mem);
    if (!utc || !local_time)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    utc->tick = local_time->tick - rtc_local_time_offset_seconds(emuenv) * VITA_CLOCKS_PER_SEC;

    return 0;
}

EXPORT(int, _sceRtcConvertUtcToLocalTime, Ptr<const SceRtcTick> pUtc, Ptr<SceRtcTick> pLocalTime) {
    TRACY_FUNC(_sceRtcConvertUtcToLocalTime, pUtc, pLocalTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!pUtc.valid(caller->cpu->mem) || !pLocalTime.valid(caller->cpu->mem)) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    auto *utc = pUtc.get(caller->cpu->mem);
    auto *local_time = pLocalTime.get(caller->cpu->mem);
    if (!utc || !local_time)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    local_time->tick = utc->tick + rtc_local_time_offset_seconds(emuenv) * VITA_CLOCKS_PER_SEC;
    return 0;
}

EXPORT(int, _sceRtcFormatRFC2822) {
    TRACY_FUNC(_sceRtcFormatRFC2822);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcFormatRFC2822LocalTime) {
    TRACY_FUNC(_sceRtcFormatRFC2822LocalTime);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcFormatRFC3339) {
    TRACY_FUNC(_sceRtcFormatRFC3339);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcFormatRFC3339LocalTime) {
    TRACY_FUNC(_sceRtcFormatRFC3339LocalTime);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentAdNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentAdNetworkTick, tick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!tick.valid(caller->cpu->mem))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    auto *tick_ptr = tick.get(caller->cpu->mem);
    if (!tick_ptr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    set_emulated_network_tick(tick_ptr, emuenv.kernel.base_tick.tick);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentClock, Ptr<SceDateTime> datePtr, int iTimeZone) {
    TRACY_FUNC(_sceRtcGetCurrentClock, datePtr, iTimeZone);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!datePtr.valid(caller->cpu->mem)) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    auto *date = datePtr.get(caller->cpu->mem);
    if (!date)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);

    uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + iTimeZone * 60 * 60 * VITA_CLOCKS_PER_SEC;
    __RtcTicksToPspTime(date, tick);

    return 0;
}

EXPORT(int, _sceRtcGetCurrentClockLocalTime, Ptr<SceDateTime> datePtr) {
    TRACY_FUNC(_sceRtcGetCurrentClockLocalTime, datePtr);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!datePtr.valid(caller->cpu->mem)) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    auto *date = datePtr.get(caller->cpu->mem);
    if (!date)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);

    uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + rtc_local_time_offset_seconds(emuenv) * VITA_CLOCKS_PER_SEC;
    __RtcTicksToPspTime(date, tick);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentDebugNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentDebugNetworkTick, tick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!tick.valid(caller->cpu->mem))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    auto *tick_ptr = tick.get(caller->cpu->mem);
    if (!tick_ptr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    set_emulated_network_tick(tick_ptr, emuenv.kernel.base_tick.tick);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentGpsTick) {
    TRACY_FUNC(_sceRtcGetCurrentGpsTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentNetworkTick, tick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!tick.valid(caller->cpu->mem))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    auto *tick_ptr = tick.get(caller->cpu->mem);
    if (!tick_ptr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    set_emulated_network_tick(tick_ptr, emuenv.kernel.base_tick.tick);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentRetainedNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentRetainedNetworkTick, tick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!tick.valid(caller->cpu->mem))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    auto *tick_ptr = tick.get(caller->cpu->mem);
    if (!tick_ptr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    set_emulated_network_tick(tick_ptr, emuenv.kernel.base_tick.tick);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentTick, tick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!tick.valid(caller->cpu->mem))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    SceRtcTick *tick_ptr = tick.get(caller->cpu->mem);
    if (tick_ptr == nullptr) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick_ptr->tick = rtc_get_ticks(emuenv.kernel.base_tick.tick);

    return 0;
}

EXPORT(int, _sceRtcGetLastAdjustedTick) {
    TRACY_FUNC(_sceRtcGetLastAdjustedTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetLastReincarnatedTick) {
    TRACY_FUNC(_sceRtcGetLastReincarnatedTick);
    return UNIMPLEMENTED();
}

EXPORT(SceULong64, sceRtcGetAccumulativeTime) {
    TRACY_FUNC(sceRtcGetAccumulativeTime);
    STUBBED("sceRtcGetAccumulativeTime");
    return rtc_get_ticks(emuenv.kernel.base_tick.tick);
}

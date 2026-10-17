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
#include <mem/functions.h>
#include <rtc/rtc.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceRtc);

int rtc_local_time_offset_minutes(EmuEnvState &emuenv) {
    {
        std::lock_guard lock(emuenv.rtc_config_mutex);
        if (emuenv.rtc_config_initialized)
            return emuenv.rtc_timezone_minutes + static_cast<int>(emuenv.rtc_daylight_saving_minutes);
    }
    return rtc_local_offset_minutes();
}

static void set_emulated_network_tick(SceRtcTick *tick, uint64_t base_tick) {
    // Syscon's separate auxiliary network tick stores are not emulated.
    tick->tick = rtc_get_ticks(base_tick);
}

EXPORT(int, _sceRtcConvertLocalTimeToUtc, Ptr<const SceRtcTick> pLocalTime, Ptr<SceRtcTick> pUtc) {
    TRACY_FUNC(_sceRtcConvertLocalTimeToUtc, pLocalTime, pUtc);
    if (!pUtc || !pLocalTime)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    SceRtcTick local_time;
    if (!copy_from_guest(caller->cpu->mem, &local_time, pLocalTime.address(), sizeof(local_time)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt64 offset = static_cast<SceInt64>(rtc_local_time_offset_minutes(emuenv)) * 60 * VITA_CLOCKS_PER_SEC;
    // The tick wraps like a 64 bit sum, with no clamp at tick 0.
    const SceRtcTick utc = { local_time.tick - offset };
    if (!copy_to_guest(caller->cpu->mem, pUtc.address(), &utc, sizeof(utc)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, _sceRtcConvertUtcToLocalTime, Ptr<const SceRtcTick> pUtc, Ptr<SceRtcTick> pLocalTime) {
    TRACY_FUNC(_sceRtcConvertUtcToLocalTime, pUtc, pLocalTime);
    if (!pUtc || !pLocalTime)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    SceRtcTick utc;
    if (!copy_from_guest(caller->cpu->mem, &utc, pUtc.address(), sizeof(utc)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt64 offset = static_cast<SceInt64>(rtc_local_time_offset_minutes(emuenv)) * 60 * VITA_CLOCKS_PER_SEC;
    const SceRtcTick local_time = { utc.tick + offset };
    if (!copy_to_guest(caller->cpu->mem, pLocalTime.address(), &local_time, sizeof(local_time)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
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
    if (!datePtr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;

    // The zone counts minutes and isn't range checked
    const uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + static_cast<SceInt64>(iTimeZone) * 60 * VITA_CLOCKS_PER_SEC;
    SceDateTime date = {};
    __RtcTicksToPspTime(&date, tick);
    if (!copy_to_guest(caller->cpu->mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return 0;
}

EXPORT(int, _sceRtcGetCurrentClockLocalTime, Ptr<SceDateTime> datePtr) {
    TRACY_FUNC(_sceRtcGetCurrentClockLocalTime, datePtr);
    if (!datePtr)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const SceInt64 offset = static_cast<SceInt64>(rtc_local_time_offset_minutes(emuenv)) * 60 * VITA_CLOCKS_PER_SEC;
    const uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + offset;
    SceDateTime date = {};
    __RtcTicksToPspTime(&date, tick);
    if (!copy_to_guest(caller->cpu->mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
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
    if (!tick)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const SceRtcTick now = { rtc_get_ticks(emuenv.kernel.base_tick.tick) };
    if (!copy_to_guest(caller->cpu->mem, tick.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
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
    if (!tick)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const SceRtcTick now = { rtc_get_ticks(emuenv.kernel.base_tick.tick) };
    if (!copy_to_guest(caller->cpu->mem, tick.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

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

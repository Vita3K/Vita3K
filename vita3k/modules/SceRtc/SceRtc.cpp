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

#include <kernel/state.h>
#include <rtc/rtc.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceRtc);

EXPORT(int, _sceRtcConvertLocalTimeToUtc, Ptr<const SceRtcTick> pLocalTime, Ptr<SceRtcTick> pUtc) {
    TRACY_FUNC(_sceRtcConvertLocalTimeToUtc, pLocalTime, pUtc);
    if (!pUtc || !pLocalTime)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    // An input that can't be read leaves the output as it was
    SceRtcTick local_time;
    if (!copy_from_guest(emuenv.mem, &local_time, pLocalTime.address(), sizeof(local_time)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt64 offset = static_cast<SceInt64>(rtc_local_offset_minutes()) * 60 * VITA_CLOCKS_PER_SEC;
    // The tick wraps like a 64 bit sum, with no clamp at tick 0
    const SceRtcTick utc = { local_time.tick - offset };
    if (!copy_to_guest(emuenv.mem, pUtc.address(), &utc, sizeof(utc)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, _sceRtcConvertUtcToLocalTime, Ptr<const SceRtcTick> pUtc, Ptr<SceRtcTick> pLocalTime) {
    TRACY_FUNC(_sceRtcConvertUtcToLocalTime, pUtc, pLocalTime);
    if (!pLocalTime || !pUtc)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    // An input that can't be read leaves the output as it was
    SceRtcTick utc;
    if (!copy_from_guest(emuenv.mem, &utc, pUtc.address(), sizeof(utc)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt64 offset = static_cast<SceInt64>(rtc_local_offset_minutes()) * 60 * VITA_CLOCKS_PER_SEC;
    const SceRtcTick local_time = { utc.tick + offset };
    if (!copy_to_guest(emuenv.mem, pLocalTime.address(), &local_time, sizeof(local_time)))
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

EXPORT(int, _sceRtcGetCurrentAdNetworkTick) {
    TRACY_FUNC(_sceRtcGetCurrentAdNetworkTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentClock, Ptr<SceDateTime> datePtr, int iTimeZone) {
    TRACY_FUNC(_sceRtcGetCurrentClock, datePtr, iTimeZone);
    if (!datePtr) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    // The zone counts minutes and isn't range checked
    const uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + static_cast<SceInt64>(iTimeZone) * 60 * VITA_CLOCKS_PER_SEC;
    SceDateTime date = {};
    __RtcTicksToPspTime(&date, tick);
    if (!copy_to_guest(emuenv.mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return 0;
}

EXPORT(int, _sceRtcGetCurrentClockLocalTime, Ptr<SceDateTime> datePtr) {
    TRACY_FUNC(_sceRtcGetCurrentClockLocalTime, datePtr);
    if (!datePtr) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    const SceInt64 offset = static_cast<SceInt64>(rtc_local_offset_minutes()) * 60 * VITA_CLOCKS_PER_SEC;
    const uint64_t tick = rtc_get_ticks(emuenv.kernel.base_tick.tick) + offset;
    SceDateTime date = {};
    __RtcTicksToPspTime(&date, tick);
    if (!copy_to_guest(emuenv.mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, _sceRtcGetCurrentDebugNetworkTick) {
    TRACY_FUNC(_sceRtcGetCurrentDebugNetworkTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentGpsTick) {
    TRACY_FUNC(_sceRtcGetCurrentGpsTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentNetworkTick, tick);
    if (!tick) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    const SceRtcTick now = { rtc_get_ticks(emuenv.kernel.base_tick.tick) };
    if (!copy_to_guest(emuenv.mem, tick.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return 0;
}

EXPORT(int, _sceRtcGetCurrentRetainedNetworkTick) {
    TRACY_FUNC(_sceRtcGetCurrentRetainedNetworkTick);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceRtcGetCurrentTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_sceRtcGetCurrentTick, tick);
    if (!tick) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    const SceRtcTick now = { rtc_get_ticks(emuenv.kernel.base_tick.tick) };
    if (!copy_to_guest(emuenv.mem, tick.address(), &now, sizeof(now)))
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

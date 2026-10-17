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

#include "../SceRtc/SceRtc.h"
#include "rtc_guest.h"
#include <module/guest_string.h>
#include <module/module.h>

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <rtc/rtc.h>

#include <util/safe_time.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <new>
#include <string_view>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceRtcUser);

#define VITA_CLOCKS_PER_SEC 1000000

template <typename T>
T *get_caller_pointer(const ThreadStatePtr &caller, Ptr<T> pointer) {
    if (!caller || !caller->cpu || !pointer.valid(caller->cpu->mem))
        return nullptr;
    return pointer.get(caller->cpu->mem);
}

static int check_rtc_date(const SceDateTime *time, const char *export_name) {
    if (!time)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (time->month < 1 || time->month > 12) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_MONTH);
    }
    if (time->day < 1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
    }
    switch (time->month) {
    case 4: // April
    case 6: // June
    case 9: // September
    case 11: // November
        if (time->day > 30) {
            return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
        }
        break;
    case 2: // February
        if ((time->year % 400 == 0) || (time->year % 100 != 0 && time->year % 4 == 0)) {
            if (time->day > 29) {
                return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
            }
        } else {
            if (time->day > 28) {
                return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
            }
        }
        break;
    default:
        if (time->day > 31) {
            return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
        }
        break;
    }
    if (time->hour > 23) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_HOUR);
    }
    if (time->minute > 59) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_MINUTE);
    }
    if (time->second > 59) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_SECOND);
    }
    if (time->microsecond > 999999) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_MICROSECOND);
    }
    return 0;
}

EXPORT(int, sceRtcCheckValid, Ptr<const SceDateTime> pTime) {
    TRACY_FUNC(sceRtcCheckValid, pTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    return check_rtc_date(get_caller_pointer(caller, pTime), export_name);
}

EXPORT(int, sceRtcCompareTick, Ptr<const SceRtcTick> tick1, Ptr<const SceRtcTick> tick2) {
    TRACY_FUNC(sceRtcCompareTick, tick1, tick2);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const auto *first = get_caller_pointer(caller, tick1);
    const auto *second = get_caller_pointer(caller, tick2);
    if (!first || !second)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    return (first->tick < second->tick) ? -1 : ((first->tick > second->tick) ? 1 : 0);
}

EXPORT(int, sceRtcConvertLocalTimeToUtc, Ptr<const SceRtcTick> pLocalTime, Ptr<SceRtcTick> pUtc) {
    TRACY_FUNC(sceRtcConvertLocalTimeToUtc, pLocalTime, pUtc);
    return CALL_EXPORT(_sceRtcConvertLocalTimeToUtc, pLocalTime, pUtc);
}

EXPORT(int, sceRtcConvertUtcToLocalTime, Ptr<const SceRtcTick> pUtc, Ptr<SceRtcTick> pLocalTime) {
    TRACY_FUNC(sceRtcConvertUtcToLocalTime, pUtc, pLocalTime);
    return CALL_EXPORT(_sceRtcConvertUtcToLocalTime, pUtc, pLocalTime);
}

EXPORT(int, sceRtcFormatRFC2822) {
    TRACY_FUNC(sceRtcFormatRFC2822);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcFormatRFC2822LocalTime, Ptr<char> pszDateTime, Ptr<const SceRtcTick> utc) {
    TRACY_FUNC(sceRtcFormatRFC2822LocalTime, pszDateTime, utc);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *date_time = get_caller_pointer(caller, pszDateTime);
    const auto *utc_tick = utc ? get_caller_pointer(caller, utc) : nullptr;
    if (!date_time || (utc && !utc_tick))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    // The following code is from PPSSPP
    // Copyright (c) 2012- PPSSPP Project.

    // Get timezone difference
    std::time_t epoch_plus_11h = 60 * 60 * 11;
    tm epoch_localtime = {};
    tm epoch_gmtime = {};
    SAFE_LOCALTIME(&epoch_plus_11h, &epoch_localtime);
    SAFE_GMTIME(&epoch_plus_11h, &epoch_gmtime);

    auto local_tz_hour = epoch_localtime.tm_hour;
    const auto local_tz_minute = epoch_localtime.tm_min;
    const auto gmt_tz_hour = epoch_gmtime.tm_hour;
    const auto gmt_tz_minute = epoch_gmtime.tm_min;
    const auto tz_minute_diff = local_tz_minute - gmt_tz_minute;
    if (tz_minute_diff != 0 && gmt_tz_hour > local_tz_hour)
        local_tz_hour++;
    const auto tz_hour_diff = local_tz_hour - gmt_tz_hour;

    if (utc_tick) { // format utc in localtime
        SceDateTime date{};
        tm gmt = {};
        __RtcTicksToPspTime(&date, utc_tick->tick);
        __RtcPspTimeToTm(&gmt, &date);
        while (gmt.tm_year < 70)
            gmt.tm_year += 400;
        while (gmt.tm_year >= 470)
            gmt.tm_year -= 400;

        time_t time = rtc_timegm(&gmt);
        tm current_localtime = {};
        SAFE_LOCALTIME(&time, &current_localtime);

        char *end = date_time + 32;
        date_time += strftime(date_time, end - date_time, "%a, %d %b ", &current_localtime);
        date_time += snprintf(date_time, end - date_time, "%04d", date.year);
        date_time += strftime(date_time, end - date_time, " %H:%M:%S ", &current_localtime);

        if (local_tz_hour < gmt_tz_hour || current_localtime.tm_mday < gmt.tm_mday) {
            date_time += snprintf(date_time, end - date_time, "-%02d%02d", abs(tz_hour_diff), abs(tz_minute_diff));
        } else {
            date_time += snprintf(date_time, end - date_time, "+%02d%02d", abs(tz_hour_diff), abs(tz_minute_diff));
        }
    } else { // format current time
        time_t time = std::time(nullptr);
        tm local_time = {};
        tm gmt = {};

        SAFE_LOCALTIME(&time, &local_time);
        SAFE_GMTIME(&time, &gmt);

        char *end = date_time + 32;
        date_time += strftime(date_time, end - date_time, "%a, %d %b ", &local_time);
        date_time += snprintf(date_time, end - date_time, "%04d", local_time.tm_year + 1900);
        date_time += strftime(date_time, end - date_time, " %H:%M:%S ", &local_time);

        if (local_tz_hour < gmt_tz_hour || local_time.tm_mday < gmt.tm_mday) {
            date_time += snprintf(date_time, end - date_time, "-%02d%02d", abs(tz_hour_diff), abs(tz_minute_diff));
        } else {
            date_time += snprintf(date_time, end - date_time, "+%02d%02d", abs(tz_hour_diff), abs(tz_minute_diff));
        }
    }
    return 0;
}

EXPORT(int, sceRtcFormatRFC3339, Ptr<char> pszDateTime, Ptr<const SceRtcTick> pUtc, int offset) {
    TRACY_FUNC(sceRtcFormatRFC3339, pszDateTime.address(), pUtc.address(), offset);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (!pszDateTime)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (offset < -1439 || offset > 1439)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);

    MemState &mem = thread->cpu->mem;
    try {
        const GuestMemoryRange output_range{ pszDateTime.address(), offset == 0 ? 24u : 29u };
        uint64_t pin = 0;
        if (pUtc) {
            const std::array ranges{ output_range, GuestMemoryRange{ pUtc.address(), sizeof(SceRtcTick) } };
            pin = pin_guest_memory(mem, ranges);
        } else {
            const std::array ranges{ output_range };
            pin = pin_guest_memory(mem, ranges);
        }
        if (!pin)
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        struct PinGuard {
            MemState &mem;
            uint64_t pin;
            ~PinGuard() { unpin_guest_memory(mem, pin); }
        } guard{ mem, pin };

        uint64_t ticks = rtc_get_ticks(emuenv.kernel.base_tick.tick);
        if (pUtc) {
            SceRtcTick utc{};
            if (!threadmgr::copy_sync_guest_bytes(mem, pUtc.address(), &utc, sizeof(utc), false))
                return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
            ticks = utc.tick;
        }
        const uint64_t input_ticks = ticks;
        if (ticks > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);

        const int64_t offset_ticks = static_cast<int64_t>(offset) * 60 * VITA_CLOCKS_PER_SEC;
        const uint64_t max_tick = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        if ((offset_ticks < 0 && ticks < static_cast<uint64_t>(-offset_ticks)) || (offset_ticks > 0 && ticks > max_tick - static_cast<uint64_t>(offset_ticks)))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
        ticks = static_cast<uint64_t>(static_cast<int64_t>(ticks) + offset_ticks);

        SceDateTime date{};
        __RtcTicksToPspTime(&date, ticks);
        char formatted[29]{};
        const int offset_magnitude = offset < 0 ? -offset : offset;
        const int length = offset == 0
            ? std::snprintf(formatted, sizeof(formatted), "%04d-%02d-%02dT%02d:%02d:%02d.%02dZ",
                  date.year, date.month, date.day, date.hour, date.minute, date.second, date.microsecond / 10000)
            : std::snprintf(formatted, sizeof(formatted), "%04d-%02d-%02dT%02d:%02d:%02d.%02d%c%02d:%02d",
                  date.year, date.month, date.day, date.hour, date.minute, date.second, date.microsecond / 10000,
                  offset < 0 ? '-' : '+', offset_magnitude / 60, offset_magnitude % 60);
        if (length < 0 || static_cast<size_t>(length) >= sizeof(formatted))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
        if (!threadmgr::copy_sync_guest_bytes(mem, pszDateTime.address(), formatted, static_cast<size_t>(length) + 1, true))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        return 0;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot pin guest arguments for sceRtcFormatRFC3339");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
}

EXPORT(int, sceRtcFormatRFC3339LocalTime) {
    TRACY_FUNC(sceRtcFormatRFC3339LocalTime);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcGetCurrentClock, Ptr<SceDateTime> datePtr, int iTimeZone) {
    TRACY_FUNC(sceRtcGetCurrentClock, datePtr, iTimeZone);
    return CALL_EXPORT(_sceRtcGetCurrentClock, datePtr, iTimeZone);
}

EXPORT(int, sceRtcGetCurrentClockLocalTime, Ptr<SceDateTime> datePtr) {
    TRACY_FUNC(sceRtcGetCurrentClockLocalTime, datePtr);
    return CALL_EXPORT(_sceRtcGetCurrentClockLocalTime, datePtr);
}

EXPORT(int, sceRtcGetCurrentAdNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(sceRtcGetCurrentAdNetworkTick, tick);
    return CALL_EXPORT(_sceRtcGetCurrentAdNetworkTick, tick);
}

EXPORT(int, sceRtcGetCurrentNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(sceRtcGetCurrentNetworkTick, tick);
    return CALL_EXPORT(_sceRtcGetCurrentNetworkTick, tick);
}

EXPORT(int, sceRtcGetCurrentDebugNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(sceRtcGetCurrentDebugNetworkTick, tick);
    return CALL_EXPORT(_sceRtcGetCurrentDebugNetworkTick, tick);
}

EXPORT(int, sceRtcGetCurrentTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(sceRtcGetCurrentTick, tick);
    return CALL_EXPORT(_sceRtcGetCurrentTick, tick);
}

EXPORT(int, sceRtcGetCurrentGpsTick) {
    TRACY_FUNC(sceRtcGetCurrentGpsTick);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcGetCurrentRetainedNetworkTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(sceRtcGetCurrentRetainedNetworkTick, tick);
    return CALL_EXPORT(_sceRtcGetCurrentRetainedNetworkTick, tick);
}

EXPORT(int, sceRtcGetDayOfWeek, int year, int month, int day) {
    TRACY_FUNC(sceRtcGetDayOfWeek, year, month, day);
    if (month < 1 || month > 12) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_MONTH);
    }
    if (year < 0) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    }
    if (day < 1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
    }
    switch (month) {
    case 4: // April
    case 6: // June
    case 9: // September
    case 11: // November
        if (day > 30) {
            return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
        }
        break;
    case 2: // February
        if ((year % 400 == 0) || (year % 100 != 0 && year % 4 == 0)) {
            if (day > 29) {
                return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
            }
        } else {
            if (day > 28) {
                return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
            }
        }
        break;
    default:
        if (day > 31) {
            return RET_ERROR(SCE_RTC_ERROR_INVALID_DAY);
        }
        break;
    }

    // https://en.wikipedia.org/wiki/Determination_of_the_day_of_the_week#Implementation-dependent_methods
    day += month < 3 ? year-- : year - 2;
    int weekday = (23 * month / 9 + day + 4 + year / 4 - year / 100 + year / 400) % 7;
    return weekday;
}

EXPORT(int, sceRtcGetDayOfYear) {
    TRACY_FUNC(sceRtcGetDayOfYear);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcGetDaysInMonth, int year, int month) {
    TRACY_FUNC(sceRtcGetDaysInMonth, year, month);
    if (month < 1 || month > 12) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_MONTH);
    }
    if (year < 0) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    }

    switch (month) {
    case 4: // April
    case 6: // June
    case 9: // September
    case 11: // November
        return 30;
    case 2: // February
        if ((year % 400 == 0) || (year % 100 != 0 && year % 4 == 0)) {
            return 29;
        } else {
            return 28;
        }
    }
    return 31;
}

EXPORT(int, sceRtcGetDosTime, Ptr<const SceDateTime> datePtr, Ptr<uint32_t> dosTimePtr) {
    TRACY_FUNC(sceRtcGetDosTime, datePtr, dosTimePtr);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const auto *date = get_caller_pointer(caller, datePtr);
    auto *dos_time = get_caller_pointer(caller, dosTimePtr);
    if (!date || !dos_time)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    // The following code is from PPSSPP
    // Copyright (c) 2012- PPSSPP Project.
    if (date->year < 1980) {
        *dos_time = 0;
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
    } else if (date->year >= 2108) {
        *dos_time = 0xFF9FBF7D;
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
    }

    int year = ((date->year - 1980) & 0x7F) << 9;
    int month = (date->month & 0xF) << 5;
    int hour = (date->hour & 0x1F) << 11;
    int minute = (date->minute & 0x3F) << 5;
    int day = date->day & 0x1F;
    int second = (date->second >> 1) & 0x1F;
    int ymd = year | month | day;
    int hms = hour | minute | second;

    *dos_time = (ymd << 16) | hms;

    return 0;
}

EXPORT(int, sceRtcGetLastAdjustedTick) {
    TRACY_FUNC(sceRtcGetLastAdjustedTick);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcGetLastReincarnatedTick) {
    TRACY_FUNC(sceRtcGetLastReincarnatedTick);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcGetTick, Ptr<SceDateTime> datePtr, Ptr<SceRtcTick> pTick) {
    TRACY_FUNC(sceRtcGetTick, datePtr, pTick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const auto *date = get_caller_pointer(caller, Ptr<const SceDateTime>(datePtr));
    auto *tick = get_caller_pointer(caller, pTick);
    if (!date || !tick) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick->tick = __RtcPspTimeToTicks(date);

    return 0;
}

EXPORT(unsigned int, sceRtcGetTickResolution) {
    TRACY_FUNC(sceRtcGetTickResolution);
    return VITA_CLOCKS_PER_SEC;
}

EXPORT(int, sceRtcGetTime_t, Ptr<const SceDateTime> datePtr, Ptr<uint32_t> timePtr) {
    TRACY_FUNC(sceRtcGetTime_t, datePtr, timePtr);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    return rtc_guest::get_time(thread->cpu->mem, datePtr, timePtr);
}

EXPORT(int, sceRtcGetTime64_t, Ptr<const SceDateTime> datePtr, Ptr<uint64_t> timePtr) {
    TRACY_FUNC(sceRtcGetTime64_t, datePtr, timePtr);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    return rtc_guest::get_time(thread->cpu->mem, datePtr, timePtr);
}

// This is the # of microseconds between January 1, 0001 and January 1, 1601 (for Win32 FILETIME.)
constexpr uint64_t rtcFiletimeOffset = 50491123200000000ULL;

EXPORT(int, sceRtcGetWin32FileTime, Ptr<const SceDateTime> datePtr, Ptr<SceUInt64> win32TimePtr) {
    TRACY_FUNC(sceRtcGetWin32FileTime, datePtr, win32TimePtr);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const auto *date = get_caller_pointer(caller, datePtr);
    auto *win32_time = get_caller_pointer(caller, win32TimePtr);
    if (!date || !win32_time) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    auto ticks = __RtcPspTimeToTicks(date);
    if (ticks < rtcFiletimeOffset) {
        *win32_time = 0;
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
    }
    *win32_time = (ticks - rtcFiletimeOffset) * 10;
    return 0;
}

EXPORT(int, sceRtcIsLeapYear, int year) {
    TRACY_FUNC(sceRtcIsLeapYear, year);
    if (year < 0) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    }

    if ((year % 400 == 0) || (year % 100 != 0 && year % 4 == 0)) {
        return 1;
    }
    return 0;
}

EXPORT(int, sceRtcParseDateTime) {
    TRACY_FUNC(sceRtcParseDateTime);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcParseRFC3339, Ptr<SceRtcTick> tick, Ptr<const char> str) {
    TRACY_FUNC(sceRtcParseRFC3339, tick.address(), str.address());
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (!tick || !str)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);

    MemState &mem = thread->cpu->mem;
    constexpr size_t max_input_size = 128;
    std::array<char, max_input_size> input_buffer{};
    uint32_t input_length = 0;
    try {
        if (module::bounded_guest_string_length(mem, str.address(), input_buffer.size(), input_length)
            != module::GuestStringError::none)
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        if (input_length >= input_buffer.size())
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);

        const std::array ranges{ GuestMemoryRange{ tick.address(), sizeof(SceRtcTick) },
            GuestMemoryRange{ str.address(), input_length + 1 } };
        const uint64_t pin = pin_guest_memory(mem, ranges);
        if (!pin)
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        struct PinGuard {
            MemState &mem;
            uint64_t pin;
            ~PinGuard() { unpin_guest_memory(mem, pin); }
        } guard{ mem, pin };

        if (!threadmgr::copy_sync_guest_bytes(mem, str.address(), input_buffer.data(), input_length + 1, false))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);

        const std::string_view input(input_buffer.data(), input_length);
        const auto is_digit = [](char value) { return value >= '0' && value <= '9'; };
        const auto uppercase = [](char value) { return value >= 'a' && value <= 'z' ? value - ('a' - 'A') : value; };
        const auto parse_two_digits = [&](size_t position, int &value) {
            if (position + 1 >= input.size() || !is_digit(input[position]) || !is_digit(input[position + 1]))
                return false;
            value = (input[position] - '0') * 10 + input[position + 1] - '0';
            return true;
        };
        if (input.size() < 20 || !is_digit(input[0]) || !is_digit(input[1]) || !is_digit(input[2]) || !is_digit(input[3]))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);

        SceDateTime time{};
        time.year = (input[0] - '0') * 1000 + (input[1] - '0') * 100 + (input[2] - '0') * 10 + input[3] - '0';
        int value = 0;
        if (input[4] != '-' || !parse_two_digits(5, value))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        time.month = value;
        if (input[7] != '-' || !parse_two_digits(8, value))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        time.day = value;
        if (uppercase(input[10]) != 'T' || !parse_two_digits(11, value))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        time.hour = value;
        if (input[13] != ':' || !parse_two_digits(14, value))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        time.minute = value;
        if (input[16] != ':' || !parse_two_digits(17, value))
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        time.second = value;

        size_t position = 19;
        time.microsecond = 0;
        if (position < input.size() && input[position] == '.') {
            unsigned int scale = 100000;
            ++position;
            while (position < input.size() && is_digit(input[position])) {
                if (scale) {
                    time.microsecond += (input[position] - '0') * scale;
                    scale /= 10;
                }
                ++position;
            }
        }

        int offset = 0;
        if (position >= input.size())
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        if (uppercase(input[position]) != 'Z') {
            if ((input[position] != '-' && input[position] != '+') || position + 5 >= input.size())
                return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
            int hours = 0;
            int minutes = 0;
            if (!parse_two_digits(position + 1, hours) || input[position + 3] != ':' || !parse_two_digits(position + 4, minutes))
                return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
            offset = hours * 60 + minutes;
            if (input[position] == '-')
                offset = -offset;
        }

        const int valid = check_rtc_date(&time, export_name);
        if (valid != 0 && (valid != SCE_RTC_ERROR_INVALID_SECOND || time.second != 60))
            return valid;

        const int64_t utc_offset = -static_cast<int64_t>(offset) * 60 * VITA_CLOCKS_PER_SEC;
        SceRtcTick result{ __RtcPspTimeToTicks(&time) + static_cast<uint64_t>(utc_offset) };
        if (!threadmgr::copy_sync_guest_bytes(mem, tick.address(), &result, sizeof(result), true))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        return 0;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot pin guest arguments for sceRtcParseRFC3339");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
}

EXPORT(int, sceRtcSetDosTime) {
    TRACY_FUNC(sceRtcSetDosTime);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcSetTick, Ptr<SceDateTime> datePtr, Ptr<const SceRtcTick> pTick) {
    TRACY_FUNC(sceRtcSetTick, datePtr, pTick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *date = get_caller_pointer(caller, datePtr);
    const auto *tick = get_caller_pointer(caller, pTick);
    if (!date || !tick) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    __RtcTicksToPspTime(date, tick->tick);
    return 0;
}

EXPORT(int, sceRtcSetTime64_t, Ptr<SceDateTime> datePtr, uint64_t iTime) {
    TRACY_FUNC(sceRtcSetTime64_t, datePtr, iTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *date = get_caller_pointer(caller, datePtr);
    if (!date) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    uint64_t ticks = RTC_OFFSET + iTime * VITA_CLOCKS_PER_SEC;
    __RtcTicksToPspTime(date, ticks);
    return 0;
}

EXPORT(int, sceRtcSetTime_t, Ptr<SceDateTime> datePtr, uint32_t iTime) {
    TRACY_FUNC(sceRtcSetTime_t, datePtr, iTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *date = get_caller_pointer(caller, datePtr);
    if (!date) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    uint64_t ticks = RTC_OFFSET + iTime * VITA_CLOCKS_PER_SEC;
    __RtcTicksToPspTime(date, ticks);
    return 0;
}

EXPORT(int, sceRtcSetWin32FileTime) {
    TRACY_FUNC(sceRtcSetWin32FileTime);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRtcTickAddDays, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceInt lAdd) {
    TRACY_FUNC(sceRtcTickAddDays, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * (VITA_CLOCKS_PER_SEC * 86400ull);
    return 0;
}

EXPORT(int, sceRtcTickAddHours, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceInt lAdd) {
    TRACY_FUNC(sceRtcTickAddHours, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * (VITA_CLOCKS_PER_SEC * 3600ull);
    return 0;
}

EXPORT(int, sceRtcTickAddMicroseconds, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceLong64 lAdd) {
    TRACY_FUNC(sceRtcTickAddMicroseconds, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * (VITA_CLOCKS_PER_SEC / 1000);
    return 0;
}

EXPORT(int, sceRtcTickAddMinutes, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceLong64 lAdd) {
    TRACY_FUNC(sceRtcTickAddMinutes, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * (VITA_CLOCKS_PER_SEC * 60);
    return 0;
}

EXPORT(int, sceRtcTickAddMonths, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceInt iAdd) {
    TRACY_FUNC(sceRtcTickAddMonths, pTick0, pTick1, iAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    SceDateTime t{};
    __RtcTicksToPspTime(&t, tick1->tick);
    if (t.day == 0) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
    }
    int months = t.year * 12 + t.month - 1 + iAdd;
    t.year = months / 12;
    t.month = months % 12 + 1;
    if (t.year == 0)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    auto days_in_month = CALL_EXPORT(sceRtcGetDaysInMonth, t.year, t.month);
    t.day = std::min<decltype(t.day)>(t.day, days_in_month);
    tick0->tick = __RtcPspTimeToTicks(&t);
    return 0;
}

EXPORT(int, sceRtcTickAddSeconds, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceLong64 lAdd) {
    TRACY_FUNC(sceRtcTickAddSeconds, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * VITA_CLOCKS_PER_SEC;
    return 0;
}

EXPORT(int, sceRtcTickAddTicks, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceLong64 lAdd) {
    TRACY_FUNC(sceRtcTickAddTicks, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd;
    return 0;
}

EXPORT(int, sceRtcTickAddWeeks, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceInt lAdd) {
    TRACY_FUNC(sceRtcTickAddWeeks, pTick0, pTick1, lAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    tick0->tick = tick1->tick + lAdd * (VITA_CLOCKS_PER_SEC * 604800ull);
    return 0;
}

EXPORT(int, sceRtcTickAddYears, Ptr<SceRtcTick> pTick0, Ptr<const SceRtcTick> pTick1, SceInt iAdd) {
    TRACY_FUNC(sceRtcTickAddYears, pTick0, pTick1, iAdd);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto *tick0 = get_caller_pointer(caller, pTick0);
    const auto *tick1 = get_caller_pointer(caller, pTick1);
    if (!tick0 || !tick1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    SceDateTime t{};
    __RtcTicksToPspTime(&t, tick1->tick);
    if (t.day == 0) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_VALUE);
    }
    t.year += iAdd;
    if (t.year == 0)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    int days_in_month = CALL_EXPORT(sceRtcGetDaysInMonth, t.year, t.month);
    if (t.day > days_in_month)
        t.day = days_in_month;
    tick0->tick = __RtcPspTimeToTicks(&t);
    return 0;
}

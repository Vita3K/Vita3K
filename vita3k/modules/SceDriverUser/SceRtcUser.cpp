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
#include <module/guest_string.h>
#include <module/module.h>

#include <kernel/state.h>
#include <kernel/thread/lightweight.h>
#include <kernel/thread/thread_state.h>
#include <rtc/rtc.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <limits>
#include <locale>
#include <new>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceRtcUser);

#define VITA_CLOCKS_PER_SEC 1000000

namespace {

constexpr SceUInt64 MINUTE_TICKS = 60ULL * VITA_CLOCKS_PER_SEC;

constexpr const char *WEEKDAYS[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
constexpr const char *MONTHS[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };

// The date a formatter writes: the tick, or the current time with no tick, moved by the zone
int format_date(EmuEnvState &emuenv, const SceRtcTick *utc, int zone, SceDateTime &date, SceUInt64 &tick) {
    // The zone is checked before the tick, and a sum below tick 0 is refused
    if (zone <= -1440 || zone >= 1440)
        return SCE_RTC_ERROR_INVALID_VALUE;
    const SceUInt64 base = utc ? utc->tick : rtc_get_ticks(emuenv.kernel.base_tick.tick);
    const SceInt64 shift = static_cast<SceInt64>(zone) * static_cast<SceInt64>(MINUTE_TICKS);
    if (shift < 0 && base < static_cast<SceUInt64>(-shift))
        return SCE_RTC_ERROR_INVALID_VALUE;
    // Both formats require a four-digit year. Check before narrowing the year and
    // before a positive zone offset can wrap a large unsigned tick back to year 1.
    constexpr SceUInt64 year_10000 = 3652059ULL * 24 * 60 * MINUTE_TICKS;
    if (base >= static_cast<SceUInt64>(static_cast<SceInt64>(year_10000) - shift))
        return SCE_RTC_ERROR_INVALID_VALUE;
    tick = base + shift;
    __RtcTicksToPspTime(&date, tick);
    return 0;
}

// 2026-10-11T12:34:56.78+09:00, with Z for zone 0 and the fraction in hundredths, cut
int format_rfc3339(EmuEnvState &emuenv, char *text, const SceRtcTick *utc, int zone) {
    if (!text)
        return SCE_RTC_ERROR_INVALID_POINTER;
    SceDateTime date;
    SceUInt64 tick;
    if (const int err = format_date(emuenv, utc, zone, date, tick))
        return err;
    const int length = snprintf(text, 32, "%04u-%02u-%02uT%02u:%02u:%02u.%02u", date.year, date.month, date.day, date.hour, date.minute, date.second, date.microsecond / 10000);
    if (zone == 0)
        snprintf(text + length, 32 - length, "Z");
    else
        snprintf(text + length, 32 - length, "%c%02d:%02d", zone < 0 ? '-' : '+', std::abs(zone) / 60, std::abs(zone) % 60);
    return 0;
}

// Sun, 11 Oct 2026 12:34:56 +0900
int format_rfc2822(EmuEnvState &emuenv, char *text, const SceRtcTick *utc, int zone) {
    if (!text)
        return SCE_RTC_ERROR_INVALID_POINTER;
    SceDateTime date;
    SceUInt64 tick;
    if (const int err = format_date(emuenv, utc, zone, date, tick))
        return err;
    snprintf(text, 32, "%.3s, %02u %.3s %04u %02u:%02u:%02u %c%02d%02d", WEEKDAYS[rtc_day_of_week(tick)], date.day, MONTHS[date.month - 1], date.year,
        date.hour, date.minute, date.second, zone < 0 ? '-' : '+', std::abs(zone) / 60, std::abs(zone) % 60);
    return 0;
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

char to_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Whether the length characters at text are name, in any case
bool same_name(const char *text, size_t length, const char *name) {
    if (strlen(name) < length)
        return false;
    for (size_t i = 0; i < length; i++) {
        if (to_lower(text[i]) != to_lower(name[i]))
            return false;
    }
    return true;
}

// Reads exactly count digits
bool read_digits(const char *&p, int count, int &value) {
    value = 0;
    for (int i = 0; i < count; i++) {
        if (!is_digit(p[i]))
            return false;
        value = value * 10 + (p[i] - '0');
    }
    p += count;
    return true;
}

// Reads one to max digits
bool read_number(const char *&p, int max, int &value, int &count) {
    value = 0;
    count = 0;
    while (count < max && is_digit(*p)) {
        value = value * 10 + (*p++ - '0');
        count++;
    }
    return count > 0;
}

void skip_blanks(const char *&p) {
    while (*p == ' ' || *p == '\t')
        p++;
}

// Reads a word and gives its index in names, by its first three letters or its full name, in any case
int read_name(const char *&p, const char *const *names, int name_count) {
    const char *start = p;
    while (is_alpha(*p))
        p++;
    const size_t length = p - start;
    for (int i = 0; i < name_count; i++) {
        if ((length == 3 || length == strlen(names[i])) && same_name(start, length, names[i]))
            return i;
    }
    return -1;
}

// The tick of a date moved back by a zone in minutes, after the date check
int date_to_tick(const SceDateTime &date, int zone, SceRtcTick *out) {
    if (const int err = rtc_check_date(&date, true))
        return err;
    out->tick = __RtcPspTimeToTicks(&date) - static_cast<SceInt64>(zone) * static_cast<SceInt64>(MINUTE_TICKS);
    return 0;
}

// YYYY-MM-DDThh:mm:ss[.fraction](Z|+hh:mm|-hh:mm), the T and Z in any case, and text after the zone
// ignored. The fraction gives up to six digits of microseconds, and later ones are ignored.
int parse_rfc3339(const char *p, SceRtcTick *out) {
    int year, month, day, hour, minute, second;
    if (!read_digits(p, 4, year) || *p++ != '-' || !read_digits(p, 2, month) || *p++ != '-' || !read_digits(p, 2, day))
        return SCE_RTC_ERROR_BAD_PARSE;
    if (*p != 'T' && *p != 't')
        return SCE_RTC_ERROR_BAD_PARSE;
    p++;
    if (!read_digits(p, 2, hour) || *p++ != ':' || !read_digits(p, 2, minute) || *p++ != ':' || !read_digits(p, 2, second))
        return SCE_RTC_ERROR_BAD_PARSE;
    unsigned int microsecond = 0;
    if (*p == '.') {
        p++;
        if (!is_digit(*p))
            return SCE_RTC_ERROR_BAD_PARSE;
        unsigned int scale = 100000;
        for (; is_digit(*p); p++) {
            microsecond += (*p - '0') * scale;
            scale /= 10;
        }
    }
    int zone = 0;
    if (*p == '+' || *p == '-') {
        const int sign = *p++ == '-' ? -1 : 1;
        int zone_hour, zone_minute;
        if (!read_digits(p, 2, zone_hour) || *p++ != ':' || !read_digits(p, 2, zone_minute))
            return SCE_RTC_ERROR_BAD_PARSE;
        zone = sign * (zone_hour * 60 + zone_minute);
    } else if (*p != 'Z' && *p != 'z') {
        return SCE_RTC_ERROR_BAD_PARSE;
    }
    SceDateTime date = {};
    date.year = year;
    date.month = month;
    date.day = day;
    date.hour = hour;
    date.minute = minute;
    date.second = second;
    date.microsecond = microsecond;
    return date_to_tick(date, zone, out);
}

// The minutes the zone of an RFC 2822 date is ahead of UTC: +hhmm or -hhmm, a name or a military
// letter, none for UTC
bool read_zone(const char *&p, int &zone) {
    skip_blanks(p);
    zone = 0;
    if (*p == '\0')
        return true;
    if (*p == '+' || *p == '-') {
        const int sign = *p++ == '-' ? -1 : 1;
        int zone_hour, zone_minute;
        if (!read_digits(p, 2, zone_hour) || !read_digits(p, 2, zone_minute))
            return false;
        zone = sign * (zone_hour * 60 + zone_minute);
        return true;
    }
    static const struct {
        const char *name;
        int minutes;
    } names[] = {
        { "UT", 0 }, { "GMT", 0 }, { "EST", -300 }, { "EDT", -240 }, { "CST", -360 }, { "CDT", -300 },
        { "MST", -420 }, { "MDT", -360 }, { "PST", -480 }, { "PDT", -420 }, { "IST", 120 }
    };
    const char *start = p;
    while (is_alpha(*p))
        p++;
    const size_t length = p - start;
    if (length == 1) {
        // The Vita counts the letters A to M from 0 hours, and N to Y from 0 hours the other way.
        // J isn't a zone, and Z is UTC.
        const char letter = static_cast<char>(to_lower(*start) - 'a' + 'A');
        if (letter >= 'A' && letter <= 'M' && letter != 'J') {
            zone = (letter - 'A') * 60;
            return true;
        }
        if (letter >= 'N' && letter <= 'Y') {
            zone = -(letter - 'N') * 60;
            return true;
        }
        return letter == 'Z';
    }
    for (const auto &name : names) {
        if (strlen(name.name) == length && same_name(start, length, name.name)) {
            zone = name.minutes;
            return true;
        }
    }
    return false;
}

// hh:mm with optional :ss
bool read_time(const char *&p, SceDateTime &date) {
    int hour, minute, second = 0, count;
    if (!read_number(p, 2, hour, count) || *p++ != ':' || !read_digits(p, 2, minute))
        return false;
    if (*p == ':') {
        p++;
        if (!read_digits(p, 2, second))
            return false;
    }
    date.hour = hour;
    date.minute = minute;
    date.second = second;
    return true;
}

// An RFC 3339 date, an RFC 2822 date with its weekday, or the asctime order, after leading blanks.
// A year of two digits is 2000 to 2049 or 1950 to 1999.
int parse_date_time(const char *p, SceRtcTick *out) {
    skip_blanks(p);
    if (is_digit(*p))
        return parse_rfc3339(p, out);
    if (read_name(p, WEEKDAYS, 7) < 0)
        return SCE_RTC_ERROR_BAD_PARSE;
    SceDateTime date = {};
    int value, count, zone = 0;
    if (*p == ',') {
        // Sun, 11 Oct 2026 12:34:56 GMT
        p++;
        skip_blanks(p);
        if (!read_number(p, 2, value, count))
            return SCE_RTC_ERROR_BAD_PARSE;
        date.day = value;
        skip_blanks(p);
        const int month = read_name(p, MONTHS, 12);
        if (month < 0)
            return SCE_RTC_ERROR_BAD_PARSE;
        date.month = month + 1;
        skip_blanks(p);
        if (!read_number(p, 4, value, count) || (count != 2 && count != 4))
            return SCE_RTC_ERROR_BAD_PARSE;
        date.year = count == 2 ? value + (value < 50 ? 2000 : 1900) : value;
        skip_blanks(p);
        if (!read_time(p, date) || !read_zone(p, zone))
            return SCE_RTC_ERROR_BAD_PARSE;
    } else {
        // Sun Oct 11 12:34:56 2026
        skip_blanks(p);
        const int month = read_name(p, MONTHS, 12);
        if (month < 0)
            return SCE_RTC_ERROR_BAD_PARSE;
        date.month = month + 1;
        skip_blanks(p);
        if (!read_number(p, 2, value, count))
            return SCE_RTC_ERROR_BAD_PARSE;
        date.day = value;
        skip_blanks(p);
        if (!read_time(p, date))
            return SCE_RTC_ERROR_BAD_PARSE;
        skip_blanks(p);
        if (!read_digits(p, 4, value))
            return SCE_RTC_ERROR_BAD_PARSE;
        date.year = value;
    }
    return date_to_tick(date, zone, out);
}

} // namespace

template <typename Time>
static SceInt32 get_time_guest(MemState &mem, Ptr<const SceDateTime> date, Ptr<Time> output) {
    if (!date || !output)
        return static_cast<SceInt32>(SCE_RTC_ERROR_INVALID_POINTER);
    try {
        const std::array ranges{ GuestMemoryRange{ date.address(), sizeof(SceDateTime) },
            GuestMemoryRange{ output.address(), sizeof(Time) } };
        const uint64_t pin = pin_guest_memory(mem, ranges);
        if (!pin)
            return static_cast<SceInt32>(SCE_RTC_ERROR_INVALID_POINTER);
        struct PinGuard {
            MemState &mem;
            uint64_t pin;
            ~PinGuard() { unpin_guest_memory(mem, pin); }
        } guard{ mem, pin };
        SceDateTime value{};
        if (!threadmgr::copy_sync_guest_bytes(mem, date.address(), &value, sizeof(value), false))
            return static_cast<SceInt32>(SCE_RTC_ERROR_INVALID_POINTER);
        if (const int err = rtc_check_date(&value))
            return err;
        const uint64_t ticks = __RtcPspTimeToTicks(&value);
        if (ticks < RTC_OFFSET)
            return SCE_RTC_ERROR_INVALID_YEAR;
        Time result = static_cast<Time>((ticks - RTC_OFFSET) / VITA_CLOCKS_PER_SEC);
        if (!threadmgr::copy_sync_guest_bytes(mem, output.address(), &result, sizeof(result), true))
            return static_cast<SceInt32>(SCE_RTC_ERROR_INVALID_POINTER);
        return 0;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot pin guest arguments for RTC time conversion");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
}

template <typename T>
T *get_caller_pointer(const ThreadStatePtr &caller, Ptr<T> pointer) {
    if (!caller || !caller->cpu || !pointer.valid(caller->cpu->mem))
        return nullptr;
    return pointer.get(caller->cpu->mem);
}

EXPORT(int, sceRtcCheckValid, Ptr<const SceDateTime> pTime) {
    TRACY_FUNC(sceRtcCheckValid, pTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const auto *date = get_caller_pointer(caller, pTime);
    if (!date)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (const int err = rtc_check_date(date))
        return RET_ERROR(err);
    return 0;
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

static int format_guest_date(EmuEnvState &emuenv, SceUID thread_id, Ptr<char> text, Ptr<const SceRtcTick> utc, int zone, bool rfc3339) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu || !text)
        return SCE_RTC_ERROR_INVALID_POINTER;
    MemState &mem = thread->cpu->mem;
    SceRtcTick tick{};
    if (utc && !read_guest_memory(mem, utc.address(), &tick, sizeof(tick)))
        return SCE_RTC_ERROR_INVALID_POINTER;
    char formatted[32]{};
    const int err = rfc3339 ? format_rfc3339(emuenv, formatted, utc ? &tick : nullptr, zone)
                            : format_rfc2822(emuenv, formatted, utc ? &tick : nullptr, zone);
    if (err)
        return err;
    if (!write_guest_memory(mem, text.address(), formatted, static_cast<uint32_t>(std::strlen(formatted) + 1)))
        return SCE_RTC_ERROR_INVALID_POINTER;
    return 0;
}

EXPORT(int, sceRtcFormatRFC2822, Ptr<char> text, Ptr<const SceRtcTick> utc, int zone) {
    TRACY_FUNC(sceRtcFormatRFC2822, text, utc, zone);
    const int err = format_guest_date(emuenv, thread_id, text, utc, zone, false);
    return err ? RET_ERROR(err) : 0;
}

EXPORT(int, sceRtcFormatRFC2822LocalTime, Ptr<char> text, Ptr<const SceRtcTick> utc) {
    TRACY_FUNC(sceRtcFormatRFC2822LocalTime, text, utc);
    const int err = format_guest_date(emuenv, thread_id, text, utc, rtc_local_time_offset_minutes(emuenv), false);
    return err ? RET_ERROR(err) : 0;
}

EXPORT(int, sceRtcFormatRFC3339, Ptr<char> text, Ptr<const SceRtcTick> utc, int zone) {
    TRACY_FUNC(sceRtcFormatRFC3339, text, utc, zone);
    const int err = format_guest_date(emuenv, thread_id, text, utc, zone, true);
    return err ? RET_ERROR(err) : 0;
}

EXPORT(int, sceRtcFormatRFC3339LocalTime, Ptr<char> text, Ptr<const SceRtcTick> utc) {
    TRACY_FUNC(sceRtcFormatRFC3339LocalTime, text, utc);
    const int err = format_guest_date(emuenv, thread_id, text, utc, rtc_local_time_offset_minutes(emuenv), true);
    return err ? RET_ERROR(err) : 0;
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
    if (year < 1) {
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
    if (year < 1) {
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
    if (date->year < 1980 || date->year > 2107)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    const uint32_t ymd = ((date->year - 1980) << 9) | ((date->month & 0xF) << 5) | (date->day & 0x1F);
    const uint32_t hms = ((date->hour & 0x1F) << 11) | ((date->minute & 0x3F) << 5) | ((date->second >> 1) & 0x1F);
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

EXPORT(int, sceRtcGetTick, Ptr<const SceDateTime> datePtr, Ptr<SceRtcTick> pTick) {
    TRACY_FUNC(sceRtcGetTick, datePtr, pTick);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    auto &mem = caller->cpu->mem;
    SceDateTime date{};
    if (!datePtr || !pTick || !read_guest_memory(mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    if (const int err = rtc_check_date(&date))
        return RET_ERROR(err);
    const SceRtcTick tick{ __RtcPspTimeToTicks(&date) };
    if (!write_guest_memory(mem, pTick.address(), &tick, sizeof(tick)))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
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
    return get_time_guest(thread->cpu->mem, datePtr, timePtr);
}

EXPORT(int, sceRtcGetTime64_t, Ptr<const SceDateTime> datePtr, Ptr<uint64_t> timePtr) {
    TRACY_FUNC(sceRtcGetTime64_t, datePtr, timePtr);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }
    return get_time_guest(thread->cpu->mem, datePtr, timePtr);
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
    if (year < 1) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    }
    return rtc_is_leap_year(year) ? 1 : 0;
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
    std::array<char, max_input_size + 8> input_buffer{};
    uint32_t input_length = 0;
    try {
        if (module::bounded_guest_string_length(mem, str.address(), max_input_size, input_length)
            != module::GuestStringError::none)
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        if (input_length >= max_input_size) {
            LOG_WARN("sceRtcParseRFC3339 rejected input of {} bytes from thread {}", input_length, thread_id);
            return RET_ERROR(SCE_RTC_ERROR_BAD_PARSE);
        }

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
        input_buffer[input_length] = '\0';

        SceRtcTick result{};
        if (const int err = parse_rfc3339(input_buffer.data(), &result))
            return RET_ERROR(err);
        if (!threadmgr::copy_sync_guest_bytes(mem, tick.address(), &result, sizeof(result), true))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        return 0;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot pin guest arguments for sceRtcParseRFC3339");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
}

EXPORT(int, sceRtcParseDateTime, Ptr<SceRtcTick> tick, Ptr<const char> str) {
    TRACY_FUNC(sceRtcParseDateTime, tick.address(), str.address());
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !tick || !str)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);

    MemState &mem = thread->cpu->mem;
    constexpr size_t max_input_size = 128;
    std::array<char, max_input_size + 8> input_buffer{};
    uint32_t input_length = 0;
    try {
        if (module::bounded_guest_string_length(mem, str.address(), max_input_size, input_length)
            != module::GuestStringError::none)
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        if (input_length >= max_input_size)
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
        input_buffer[input_length] = '\0';
        SceRtcTick result{};
        if (const int err = parse_date_time(input_buffer.data(), &result))
            return RET_ERROR(err);
        if (!threadmgr::copy_sync_guest_bytes(mem, tick.address(), &result, sizeof(result), true))
            return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
        return 0;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot pin guest arguments for sceRtcParseDateTime");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
}

EXPORT(int, sceRtcSetDosTime, Ptr<SceDateTime> datePtr, uint32_t dosTime) {
    TRACY_FUNC(sceRtcSetDosTime, datePtr, dosTime);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    SceDateTime date{};
    date.year = 1980 + (dosTime >> 25);
    date.month = (dosTime >> 21) & 0xF;
    date.day = (dosTime >> 16) & 0x1F;
    date.hour = (dosTime >> 11) & 0x1F;
    date.minute = (dosTime >> 5) & 0x3F;
    date.second = (dosTime & 0x1F) * 2;
    if (!datePtr || !write_guest_memory(caller->cpu->mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    return 0;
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

    uint64_t ticks = RTC_OFFSET + static_cast<uint64_t>(iTime) * VITA_CLOCKS_PER_SEC;
    __RtcTicksToPspTime(date, ticks);
    return 0;
}

EXPORT(int, sceRtcSetWin32FileTime, Ptr<SceDateTime> datePtr, SceUInt64 win32Time) {
    TRACY_FUNC(sceRtcSetWin32FileTime, datePtr, win32Time);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!datePtr) {
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    }

    // A Win32 file time counts 100 ns from 1601-01-01
    SceDateTime date{};
    __RtcTicksToPspTime(&date, rtcFiletimeOffset + win32Time / 10);
    if (!write_guest_memory(caller->cpu->mem, datePtr.address(), &date, sizeof(date)))
        return RET_ERROR(SCE_RTC_ERROR_INVALID_POINTER);
    return 0;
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

    tick0->tick = tick1->tick + lAdd;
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
    const SceInt64 months = static_cast<SceInt64>(t.year) * 12 + t.month - 1 + iAdd;
    // A sum before year 1 is refused before it is cut to the date fields
    if (months < 12)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    t.year = static_cast<decltype(t.year)>(months / 12);
    // and so is one the cut wraps to year 0
    if (t.year == 0)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    t.month = static_cast<decltype(t.month)>(months % 12 + 1);
    const int days_in_month = rtc_days_in_month(t.year, t.month);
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
    const SceInt64 year = static_cast<SceInt64>(t.year) + iAdd;
    if (year < 1)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    t.year = static_cast<decltype(t.year)>(year);
    // a sum the cut wraps to year 0 too
    if (t.year == 0)
        return RET_ERROR(SCE_RTC_ERROR_INVALID_YEAR);
    const int days_in_month = rtc_days_in_month(t.year, t.month);
    if (t.day > days_in_month)
        t.day = days_in_month;
    tick0->tick = __RtcPspTimeToTicks(&t);
    return 0;
}

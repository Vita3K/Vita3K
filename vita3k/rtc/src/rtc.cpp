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

#include <rtc/rtc.h>

#include <util/log.h>
#include <util/safe_time.h>

static std::uint64_t rtc_ticks_since_epoch() {
    const auto now = std::chrono::high_resolution_clock::now();
    const auto now_timepoint = std::chrono::time_point_cast<VitaClocks>(now);
    return now_timepoint.time_since_epoch().count();
}

std::uint64_t rtc_base_ticks() {
    return RTC_OFFSET + std::time(nullptr) * VITA_CLOCKS_PER_SEC - rtc_ticks_since_epoch();
}

std::uint64_t rtc_get_ticks(uint64_t base_ticks) {
    return base_ticks + rtc_ticks_since_epoch();
}

// Days since 1970-01-01 of a date of the proleptic Gregorian calendar, after Howard Hinnant's
// days_from_civil, exact for every year with no 400 year shifts or host time calls
static std::int64_t days_from_civil(std::int64_t year, unsigned month, unsigned day) {
    year -= month <= 2;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const std::int64_t year_of_era = year - era * 400;
    // Signed, so an unchecked day 0 is the day before the 1st, as timegm took it, and not a wrap
    const std::int64_t mp = month > 2 ? static_cast<std::int64_t>(month) - 3 : static_cast<std::int64_t>(month) + 9;
    const std::int64_t day_of_year = (153 * mp + 2) / 5 + static_cast<std::int64_t>(day) - 1;
    const std::int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

// The date of a number of days since 1970-01-01, the inverse of days_from_civil
static void civil_from_days(std::int64_t days, std::int64_t &year, unsigned &month, unsigned &day) {
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const auto day_of_era = static_cast<unsigned>(days - era * 146097);
    const unsigned year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const unsigned day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const unsigned mp = (5 * day_of_year + 2) / 153;
    day = day_of_year - (153 * mp + 2) / 5 + 1;
    month = mp < 10 ? mp + 3 : mp - 9;
    year = static_cast<std::int64_t>(year_of_era) + era * 400 + (month <= 2);
}

// Days between 0001-01-01, tick 0, and 1970-01-01
static constexpr std::int64_t RTC_EPOCH_DAYS = 719162;
static constexpr std::uint64_t RTC_DAY_TICKS = 86400ULL * VITA_CLOCKS_PER_SEC;

bool rtc_is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int rtc_days_in_month(int year, int month) {
    static constexpr int days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return (month == 2 && rtc_is_leap_year(year)) ? 29 : days[month - 1];
}

int rtc_day_of_week(std::uint64_t ticks) {
    // 0001-01-01 is a Monday, 1, with Sunday as 0
    return static_cast<int>((ticks / RTC_DAY_TICKS + 1) % 7);
}

int rtc_check_date(const SceDateTime *date, bool allow_leap_second) {
    if (date->year < 1 || date->year > 9999)
        return SCE_RTC_ERROR_INVALID_YEAR;
    if (date->month < 1 || date->month > 12)
        return SCE_RTC_ERROR_INVALID_MONTH;
    if (date->day < 1 || date->day > rtc_days_in_month(date->year, date->month))
        return SCE_RTC_ERROR_INVALID_DAY;
    if (date->hour > 23)
        return SCE_RTC_ERROR_INVALID_HOUR;
    if (date->minute > 59)
        return SCE_RTC_ERROR_INVALID_MINUTE;
    if (date->second > (allow_leap_second ? 60 : 59))
        return SCE_RTC_ERROR_INVALID_SECOND;
    if (date->microsecond >= VITA_CLOCKS_PER_SEC)
        return SCE_RTC_ERROR_INVALID_MICROSECOND;
    return 0;
}

int rtc_local_offset_minutes() {
    const std::time_t now = std::time(nullptr);
    tm local = {};
    tm gmt = {};
    SAFE_LOCALTIME(&now, &local);
    SAFE_GMTIME(&now, &gmt);
    const auto minutes = [](const tm &t) {
        return (days_from_civil(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday) * 24 + t.tm_hour) * 60 + t.tm_min;
    };
    return static_cast<int>(minutes(local) - minutes(gmt));
}

void __RtcPspTimeToTm(tm *val, const SceDateTime *pt) {
    val->tm_year = pt->year - 1900;
    val->tm_mon = pt->month - 1;
    val->tm_mday = pt->day;
    val->tm_wday = -1;
    val->tm_yday = -1;
    val->tm_hour = pt->hour;
    val->tm_min = pt->minute;
    val->tm_sec = pt->second;
    val->tm_isdst = 0;
}

void __RtcTicksToPspTime(SceDateTime *t, std::uint64_t ticks) {
    std::int64_t year;
    unsigned month, day;
    civil_from_days(static_cast<std::int64_t>(ticks / RTC_DAY_TICKS) - RTC_EPOCH_DAYS, year, month, day);
    const std::uint64_t time_of_day = ticks % RTC_DAY_TICKS;
    const std::uint64_t seconds = time_of_day / VITA_CLOCKS_PER_SEC;
    // The year of a tick past 9999-12-31 doesn't fit and is cut like on the Vita
    t->year = static_cast<unsigned short>(year);
    t->month = static_cast<unsigned short>(month);
    t->day = static_cast<unsigned short>(day);
    t->hour = static_cast<unsigned short>(seconds / 3600);
    t->minute = static_cast<unsigned short>(seconds / 60 % 60);
    t->second = static_cast<unsigned short>(seconds % 60);
    t->microsecond = static_cast<unsigned int>(time_of_day % VITA_CLOCKS_PER_SEC);
}

std::uint64_t __RtcPspTimeToTicks(const SceDateTime *pt) {
    const std::int64_t days = days_from_civil(pt->year, pt->month, pt->day) + RTC_EPOCH_DAYS;
    const std::int64_t seconds = ((days * 24 + pt->hour) * 60 + pt->minute) * 60 + pt->second;
    return static_cast<std::uint64_t>(seconds) * VITA_CLOCKS_PER_SEC + pt->microsecond;
}

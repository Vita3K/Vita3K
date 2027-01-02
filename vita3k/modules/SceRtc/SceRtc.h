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

#pragma once

#include <module/module.h>

struct SceRtcTick;
struct SceDateTime;
struct EmuEnvState;

int rtc_local_time_offset_minutes(EmuEnvState &emuenv);

DECL_EXPORT(int, _sceRtcConvertLocalTimeToUtc, Ptr<const SceRtcTick> pLocalTime, Ptr<SceRtcTick> pUtc);
DECL_EXPORT(int, _sceRtcConvertUtcToLocalTime, Ptr<const SceRtcTick> pUtc, Ptr<SceRtcTick> pLocalTime);
DECL_EXPORT(int, _sceRtcGetCurrentClock, Ptr<SceDateTime> datePtr, int iTimeZone);
DECL_EXPORT(int, _sceRtcGetCurrentClockLocalTime, Ptr<SceDateTime> datePtr);
DECL_EXPORT(int, _sceRtcGetCurrentAdNetworkTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, _sceRtcGetCurrentDebugNetworkTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, _sceRtcGetCurrentNetworkTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, _sceRtcGetCurrentRetainedNetworkTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, _sceRtcGetCurrentTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, ksceRtcSetConf, SceUInt32 date_format, SceUInt32 time_format, SceInt32 timezone, SceUInt32 daylight_saving);
DECL_EXPORT(int, ksceRtcGetAlarmTick, Ptr<SceRtcTick> tick, Ptr<int> arg);
DECL_EXPORT(int, ksceRtcGetCurrentSecureTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, ksceRtcGetSecureAlarmTick, Ptr<SceRtcTick> tick);
DECL_EXPORT(int, ksceRtcIsAlarmed);
DECL_EXPORT(int, ksceRtcIsSecureAlarmed);
DECL_EXPORT(int, ksceRtcRegisterCallback, SceUID callback_id);
DECL_EXPORT(int, ksceRtcRegisterSecureAlarmCallback, SceUID callback_id);
DECL_EXPORT(int, ksceRtcSetAlarmTick, Ptr<const SceRtcTick> tick, int arg);
DECL_EXPORT(int, ksceRtcSetCurrentSecureTick, Ptr<const SceRtcTick> tick);
DECL_EXPORT(int, ksceRtcSetSecureAlarmTick, Ptr<const SceRtcTick> tick);
DECL_EXPORT(int, ksceRtcUnregisterCallback, SceUID callback_id);
DECL_EXPORT(int, ksceRtcUnregisterSecureAlarmCallback, SceUID callback_id);

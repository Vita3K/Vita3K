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

enum ScePowerCallbackType : uint32_t {
    SCE_POWER_CB_BATTERY_EXIST = 0x00000080U,
    SCE_POWER_CB_LOW_BATTERY = 0x00000100U,
    SCE_POWER_CB_THERMAL_SUSPEND = 0x00000200U,
    SCE_POWER_CB_LOW_BATTERY_SUSPEND = 0x00000400U,
    SCE_POWER_CB_USB_POWER = 0x00000800U,
    SCE_POWER_CB_POWER_ONLINE = 0x00001000U,
    SCE_POWER_CB_SYSTEM_SUSPEND = 0x00010000U,
    SCE_POWER_CB_SYSTEM_RESUMING = 0x00020000U,
    SCE_POWER_CB_SYSTEM_RESUME = 0x00040000U,
    SCE_POWER_CB_PROCESS_RESUMING = 0x00100000U,
    SCE_POWER_CB_PROCESS_RESUME_COMPLETE = 0x00200000U,
    SCE_POWER_CB_DISPLAY_OFF = 0x00400000U,
    SCE_POWER_CB_DISPLAY_ON = 0x00800000U,
    SCE_POWER_CB_BUTTON_PS_START_PRESS = 0x04000000U,
    SCE_POWER_CB_BUTTON_PS_POWER_PRESS = 0x08000000U,
    SCE_POWER_CB_BUTTON_PS_HOLD = 0x10000000U,
    SCE_POWER_CB_BUTTON_PS_PRESS = 0x20000000U,
    SCE_POWER_CB_BUTTON_POWER_HOLD = 0x40000000U,
    SCE_POWER_CB_BUTTON_POWER_PRESS = 0x80000000U,
    SCE_POWER_CB_VALID_MASK_KERNEL = 0xFCF71F80U,
    SCE_POWER_CB_VALID_MASK_SYSTEM = 0xFCF71F80U,
    SCE_POWER_CB_VALID_MASK_NON_SYSTEM = 0x00361180U
};

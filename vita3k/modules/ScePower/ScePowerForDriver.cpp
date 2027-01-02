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

#include <ctrl/state.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(ScePowerForDriver);

EXPORT(int, kscePowerGetSysClockFrequency) {
    TRACY_FUNC(kscePowerGetSysClockFrequency);
    return 333;
}

EXPORT(int, kscePowerSetSysClockFrequency, int freq) {
    TRACY_FUNC(kscePowerSetSysClockFrequency, freq);
    // No-op in the emulator — CPU speed is not tied to Vita clock frequency
    return 0;
}

EXPORT(int, kscePowerSetPsButtonPushTime, uint32_t time) {
    TRACY_FUNC(kscePowerSetPsButtonPushTime, time);
    emuenv.ctrl.ps_button_push_time_us.store(time, std::memory_order_release);
    return 0;
}

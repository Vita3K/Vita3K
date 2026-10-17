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

#include <ctrl/state.h>
#include <emuenv/state.h>
#include <input/physical_key.h>

#include <array>
#include <functional>

// An analog trigger counts as pressed above this value
constexpr int16_t TRIGGER_THRESHOLD = 0x3FFF;

std::array<ControllerBinding, 15> get_controller_bindings_ext(EmuEnvState &emuenv);
// SDL has no button for the analog triggers: a trigger bound to a button is stored in controller-binds as its negated axis.
// Returns that axis, or SDL_GAMEPAD_AXIS_INVALID if the value is a button.
SDL_GamepadAxis get_bound_trigger(SDL_GamepadButton bind);
bool is_binding_pressed(SDL_Gamepad *gamepad, const ControllerBinding &binding);
SceCtrlExternalInputMode get_type_of_controller(CtrlState &state, int port);
// Reads the pad the way sceCtrlPeekBufferPositive does, without a guest call.
SceUInt32 ctrl_peek_buttons(EmuEnvState &emuenv, int port);
bool ctrl_all_buttons_released(EmuEnvState &emuenv);
SceUID ctrl_active_process_id(EmuEnvState &emuenv);
void ctrl_request_active_process_id(EmuEnvState &emuenv, SceUID process_id);
void update_power_ps_button(EmuEnvState &emuenv, SceUInt32 buttons);
int ctrl_get(const SceUID thread_id, EmuEnvState &emuenv, int port, SceCtrlData2 *pData, int count, bool negative, bool is_peek, bool is_v2, bool from_ext, const char *export_name);
void refresh_controllers(CtrlState &state, EmuEnvState &emuenv);
void update_keyboard_ps_alt_state(EmuEnvState &emuenv, bool pressed);
void update_keyboard_state(EmuEnvState &emuenv, const std::function<bool(input::PhysicalKeyCode)> &key_held);

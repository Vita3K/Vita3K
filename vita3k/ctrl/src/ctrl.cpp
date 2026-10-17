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

#include <ctrl/ctrl.h>
#include <ctrl/functions.h>
#include <ctrl/state.h>

#include <config/state.h>
#include <cpu/state.h>
#include <display/functions.h>
#include <display/state.h>
#include <kernel/callback.h>
#include <kernel/power.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <touch/functions.h>
#include <util/log.h>

#include <algorithm>
#include <iterator>

void update_keyboard_ps_alt_state(EmuEnvState &emuenv, bool pressed) {
    auto &ctrl = emuenv.ctrl;
    const bool was_pressed = ctrl.ps_alt_key_pressed.exchange(pressed, std::memory_order_relaxed);
    if (pressed && !was_pressed && ctrl.shell_session_active.load(std::memory_order_acquire))
        ctrl.ps_alt_key_press_pending.store(true, std::memory_order_release);
}

void update_keyboard_state(EmuEnvState &emuenv, const std::function<bool(input::PhysicalKeyCode)> &key_held) {
    const auto &cfg = emuenv.cfg;
    const bool ps_alt_pressed = cfg.keyboard_button_psbutton_alt != input::PhysicalKeyCode::Unbound
        && cfg.keyboard_button_psbutton_alt != cfg.keyboard_button_psbutton
        && key_held(cfg.keyboard_button_psbutton_alt);
    update_keyboard_ps_alt_state(emuenv, ps_alt_pressed);

    const auto is_pressed = [&](input::PhysicalKeyCode primary, input::PhysicalKeyCode alternate) {
        return (primary != input::PhysicalKeyCode::Unbound && key_held(primary))
            || (alternate != input::PhysicalKeyCode::Unbound && key_held(alternate));
    };

    float axes[4];
    axes[0] = static_cast<float>(
        -static_cast<int>(is_pressed(cfg.keyboard_leftstick_left, cfg.keyboard_leftstick_left_alt))
        + static_cast<int>(is_pressed(cfg.keyboard_leftstick_right, cfg.keyboard_leftstick_right_alt)));
    axes[1] = static_cast<float>(
        -static_cast<int>(is_pressed(cfg.keyboard_leftstick_up, cfg.keyboard_leftstick_up_alt))
        + static_cast<int>(is_pressed(cfg.keyboard_leftstick_down, cfg.keyboard_leftstick_down_alt)));
    axes[2] = static_cast<float>(
        -static_cast<int>(is_pressed(cfg.keyboard_rightstick_left, cfg.keyboard_rightstick_left_alt))
        + static_cast<int>(is_pressed(cfg.keyboard_rightstick_right, cfg.keyboard_rightstick_right_alt)));
    axes[3] = static_cast<float>(
        -static_cast<int>(is_pressed(cfg.keyboard_rightstick_up, cfg.keyboard_rightstick_up_alt))
        + static_cast<int>(is_pressed(cfg.keyboard_rightstick_down, cfg.keyboard_rightstick_down_alt)));

    uint32_t buttons = 0;
    uint32_t buttons_ext = 0;

    const auto set_bit_if_pressed = [&](input::PhysicalKeyCode primary, input::PhysicalKeyCode alternate, uint32_t bit, uint32_t &mask) {
        if (is_pressed(primary, alternate))
            mask |= bit;
    };

    auto set_common_buttons = [&](uint32_t &mask) {
        set_bit_if_pressed(cfg.keyboard_button_select, cfg.keyboard_button_select_alt, SCE_CTRL_SELECT, mask);
        set_bit_if_pressed(cfg.keyboard_button_start, cfg.keyboard_button_start_alt, SCE_CTRL_START, mask);
        set_bit_if_pressed(cfg.keyboard_button_up, cfg.keyboard_button_up_alt, SCE_CTRL_UP, mask);
        set_bit_if_pressed(cfg.keyboard_button_right, cfg.keyboard_button_right_alt, SCE_CTRL_RIGHT, mask);
        set_bit_if_pressed(cfg.keyboard_button_down, cfg.keyboard_button_down_alt, SCE_CTRL_DOWN, mask);
        set_bit_if_pressed(cfg.keyboard_button_left, cfg.keyboard_button_left_alt, SCE_CTRL_LEFT, mask);
        set_bit_if_pressed(cfg.keyboard_button_triangle, cfg.keyboard_button_triangle_alt, SCE_CTRL_TRIANGLE, mask);
        set_bit_if_pressed(cfg.keyboard_button_circle, cfg.keyboard_button_circle_alt, SCE_CTRL_CIRCLE, mask);
        set_bit_if_pressed(cfg.keyboard_button_cross, cfg.keyboard_button_cross_alt, SCE_CTRL_CROSS, mask);
        set_bit_if_pressed(cfg.keyboard_button_square, cfg.keyboard_button_square_alt, SCE_CTRL_SQUARE, mask);
        set_bit_if_pressed(cfg.keyboard_button_psbutton, cfg.keyboard_button_psbutton_alt, SCE_CTRL_PSBUTTON, mask);
    };

    set_common_buttons(buttons);
    set_common_buttons(buttons_ext);

    set_bit_if_pressed(cfg.keyboard_button_l1, cfg.keyboard_button_l1_alt, SCE_CTRL_L, buttons);
    set_bit_if_pressed(cfg.keyboard_button_r1, cfg.keyboard_button_r1_alt, SCE_CTRL_R, buttons);

    set_bit_if_pressed(cfg.keyboard_button_l1, cfg.keyboard_button_l1_alt, SCE_CTRL_L1, buttons_ext);
    set_bit_if_pressed(cfg.keyboard_button_r1, cfg.keyboard_button_r1_alt, SCE_CTRL_R1, buttons_ext);
    set_bit_if_pressed(cfg.keyboard_button_l2, cfg.keyboard_button_l2_alt, SCE_CTRL_L2, buttons_ext);
    set_bit_if_pressed(cfg.keyboard_button_r2, cfg.keyboard_button_r2_alt, SCE_CTRL_R2, buttons_ext);
    set_bit_if_pressed(cfg.keyboard_button_l3, cfg.keyboard_button_l3_alt, SCE_CTRL_L3, buttons_ext);
    set_bit_if_pressed(cfg.keyboard_button_r3, cfg.keyboard_button_r3_alt, SCE_CTRL_R3, buttons_ext);

    const bool pinch_modifier_active = is_pressed(cfg.keyboard_pinch_modifier, cfg.keyboard_pinch_modifier_alt)
        || is_pressed(cfg.keyboard_alternate_pinch_in, cfg.keyboard_alternate_pinch_in_alt)
        || is_pressed(cfg.keyboard_alternate_pinch_out, cfg.keyboard_alternate_pinch_out_alt);
    pinch_modifier(emuenv.touch, pinch_modifier_active);

    const bool pinch_in_pressed = is_pressed(cfg.keyboard_alternate_pinch_in, cfg.keyboard_alternate_pinch_in_alt);
    const bool pinch_out_pressed = is_pressed(cfg.keyboard_alternate_pinch_out, cfg.keyboard_alternate_pinch_out_alt);
    const float pinch_auto = pinch_in_pressed == pinch_out_pressed ? 0.0f : (pinch_in_pressed ? -0.5f : 0.5f);
    pinch_automove(emuenv.touch, pinch_auto);

    std::lock_guard<std::mutex> lock(emuenv.ctrl.mutex);
    auto &ctrl = emuenv.ctrl;
    auto &kb = ctrl.keyboard_state;
    const auto now = std::chrono::steady_clock::now();
    if (now >= ctrl.keyboard_press_latch_until)
        ctrl.keyboard_press_latch = {};

    auto &latch = ctrl.keyboard_press_latch;
    const uint32_t newly_pressed_buttons = buttons & ~kb.buttons;
    const uint32_t newly_pressed_buttons_ext = buttons_ext & ~kb.buttons_ext;
    bool has_new_press = newly_pressed_buttons != 0 || newly_pressed_buttons_ext != 0;
    latch.buttons |= newly_pressed_buttons;
    latch.buttons_ext |= newly_pressed_buttons_ext;
    for (size_t i = 0; i < 4; ++i) {
        if (axes[i] != 0.f && axes[i] != kb.axes[i]) {
            latch.axes[i] = axes[i];
            has_new_press = true;
        }
    }
    if (has_new_press)
        ctrl.keyboard_press_latch_until = now + std::chrono::milliseconds(50);

    kb.buttons = buttons;
    kb.buttons_ext = buttons_ext;
    kb.axes[0] = axes[0];
    kb.axes[1] = axes[1];
    kb.axes[2] = axes[2];
    kb.axes[3] = axes[3];
}

static int reserve_port(CtrlState &state) {
    for (int i = 0; i < SCE_CTRL_MAX_WIRELESS_NUM; i++) {
        if (state.free_ports[i]) {
            state.free_ports[i] = false;
            return i;
        }
    }

    // No free port found.
    return -1;
}

SceCtrlExternalInputMode get_type_of_controller(CtrlState &state, int port) {
    for (const auto &[guid, controller] : state.controllers) {
        if (controller.port == port) {
            const auto type = SDL_GetGamepadType(controller.controller.get());
            return (type == SDL_GAMEPAD_TYPE_PS4) || (type == SDL_GAMEPAD_TYPE_PS5) ? SCE_CTRL_TYPE_DS4 : SCE_CTRL_TYPE_DS3;
        }
    }
    return SCE_CTRL_TYPE_DS3;
}

void refresh_controllers(CtrlState &state, EmuEnvState &emuenv) {
    // Remove disconnected controllers
    bool found_gyro = false;
    bool found_accel = false;
    const std::lock_guard lock(state.mutex);
    for (ControllerList::iterator controller = state.controllers.begin(); controller != state.controllers.end();) {
        if (SDL_GamepadConnected(controller->second.controller.get())) {
            found_accel |= controller->second.has_accel;
            found_gyro |= controller->second.has_gyro;

            ++controller;
        } else {
            state.free_ports[controller->second.port] = true;
            controller = state.controllers.erase(controller);
            state.controllers_num--;
        }
    }

    // Add new controllers
    int num_gamepads = 0;
    const auto gamepads = SDL_GetGamepads(&num_gamepads);
    for (int gamepad_index = 0; gamepad_index < num_gamepads; ++gamepad_index) {
        const auto gamepad_id = gamepads[gamepad_index];
        if (state.controllers_num >= SCE_CTRL_MAX_WIRELESS_NUM) {
            break;
        }

#ifdef __ANDROID__
        // for whatever reasons, fingerprint sensors are detected as controllers, filter them out
        const char *controller_name = SDL_GetGamepadNameForID(gamepad_id);
        if (controller_name != nullptr && (std::string_view(controller_name).starts_with("uinput-") || std::string_view(controller_name).starts_with("gf_")))
            continue;
#endif

        const SDL_GUID guid = SDL_GetJoystickGUIDForID(gamepad_id);
        if (!state.controllers.contains(guid)) {
            Controller new_controller;
            new_controller.port = reserve_port(state);
            if (new_controller.port == -1) { // Port not available
                break;
            }
            const GamepadPtr controller(SDL_OpenGamepad(gamepad_id), SDL_CloseGamepad);
            if (controller == nullptr) {
                continue;
            }
            auto controller_name = SDL_GetGamepadName(controller.get());
            if (controller_name == nullptr) {
                continue;
            }
            new_controller.controller = controller;
            SDL_SetGamepadPlayerIndex(controller.get(), new_controller.port);
            new_controller.name = controller_name;

            new_controller.has_gyro = SDL_GamepadHasSensor(controller.get(), SDL_SENSOR_GYRO);
            if (new_controller.has_gyro)
                SDL_SetGamepadSensorEnabled(controller.get(), SDL_SENSOR_GYRO, true);
            new_controller.has_accel = SDL_GamepadHasSensor(controller.get(), SDL_SENSOR_ACCEL);
            if (new_controller.has_accel)
                SDL_SetGamepadSensorEnabled(controller.get(), SDL_SENSOR_ACCEL, true);

            new_controller.has_led = SDL_GetBooleanProperty(SDL_GetGamepadProperties(controller.get()), SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false);
            if (new_controller.has_led) {
                auto &color = emuenv.cfg.controller_led_color;
                if (!color.empty()) {
                    color.resize(3);
                    SDL_SetGamepadLED(controller.get(), color[0], color[1], color[2]);
                }
            }

            found_gyro |= new_controller.has_gyro;
            found_accel |= new_controller.has_accel;

            state.controllers.emplace(guid, new_controller);
            state.controllers_num++;
        }
    }
    SDL_free(gamepads);
    state.has_motion_support = found_gyro && found_accel;
}

static void apply_keyboard(uint32_t *buttons, float axes[4], bool ext, EmuEnvState &emuenv) {
    const auto &kb = emuenv.ctrl.keyboard_state;
    const uint32_t kb_buttons = ext ? kb.buttons_ext : kb.buttons;

    *buttons |= kb_buttons;
    axes[0] += kb.axes[0];
    axes[1] += kb.axes[1];
    axes[2] += kb.axes[2];
    axes[3] += kb.axes[3];

    if (std::chrono::steady_clock::now() < emuenv.ctrl.keyboard_press_latch_until) {
        const auto &latch = emuenv.ctrl.keyboard_press_latch;
        *buttons |= ext ? latch.buttons_ext : latch.buttons;
        axes[0] += latch.axes[0];
        axes[1] += latch.axes[1];
        axes[2] += latch.axes[2];
        axes[3] += latch.axes[3];
    }
}

static std::array<ControllerBinding, 13> get_controller_bindings(EmuEnvState &emuenv) {
    return { {
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_BACK]), SCE_CTRL_SELECT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_START]), SCE_CTRL_START },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_UP]), SCE_CTRL_UP },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_RIGHT]), SCE_CTRL_RIGHT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_DOWN]), SCE_CTRL_DOWN },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_LEFT]), SCE_CTRL_LEFT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER]), SCE_CTRL_L },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER]), SCE_CTRL_R },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_NORTH]), SCE_CTRL_TRIANGLE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_EAST]), SCE_CTRL_CIRCLE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_SOUTH]), SCE_CTRL_CROSS },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_WEST]), SCE_CTRL_SQUARE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_GUIDE]), SCE_CTRL_PSBUTTON },
    } };
}

std::array<ControllerBinding, 15> get_controller_bindings_ext(EmuEnvState &emuenv) {
    return { {
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_BACK]), SCE_CTRL_SELECT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_LEFT_STICK]), SCE_CTRL_L3 },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_RIGHT_STICK]), SCE_CTRL_R3 },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_START]), SCE_CTRL_START },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_UP]), SCE_CTRL_UP },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_RIGHT]), SCE_CTRL_RIGHT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_DOWN]), SCE_CTRL_DOWN },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_DPAD_LEFT]), SCE_CTRL_LEFT },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER]), SCE_CTRL_L1 },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER]), SCE_CTRL_R1 },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_NORTH]), SCE_CTRL_TRIANGLE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_EAST]), SCE_CTRL_CIRCLE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_SOUTH]), SCE_CTRL_CROSS },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_WEST]), SCE_CTRL_SQUARE },
        { static_cast<SDL_GamepadButton>(emuenv.cfg.controller_binds[SDL_GAMEPAD_BUTTON_GUIDE]), SCE_CTRL_PSBUTTON },
    } };
}

SDL_GamepadAxis get_bound_trigger(SDL_GamepadButton bind) {
    switch (-static_cast<int>(bind)) {
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    default: return SDL_GAMEPAD_AXIS_INVALID;
    }
}

bool is_binding_pressed(SDL_Gamepad *gamepad, const ControllerBinding &binding) {
    const SDL_GamepadAxis trigger = get_bound_trigger(binding.controller);
    if (trigger != SDL_GAMEPAD_AXIS_INVALID)
        return SDL_GetGamepadAxis(gamepad, trigger) > TRIGGER_THRESHOLD;
    return SDL_GetGamepadButton(gamepad, binding.controller);
}

static float axis_to_axis(int16_t axis, const auto &mult) {
    const auto unsigned_axis = static_cast<float>(axis - INT16_MIN);
    assert(unsigned_axis >= 0);
    assert(unsigned_axis <= UINT16_MAX);

    const auto f = unsigned_axis / UINT16_MAX;

    const auto output = std::clamp(((f * 2) - 1) * mult, -1.0f, 1.f);

    return output;
}

static uint8_t float_to_byte(float f) {
    const auto clamped_f = std::clamp(f, -1.0f, 1.0f);
    const auto mapped = (clamped_f * 0.5f) + 0.5f;

    return static_cast<uint8_t>(mapped * 255.0f + 0.5f);
}

static void apply_controller(EmuEnvState &emuenv, uint32_t *buttons, float axes[4], SDL_Gamepad *controller, bool ext) {
    const auto &axis_binds = emuenv.cfg.controller_axis_binds;

    if (ext) {
        for (const auto &binding : get_controller_bindings_ext(emuenv)) {
            if (is_binding_pressed(controller, binding)) {
                *buttons |= binding.button;
            }
        }

        if (SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[4])) > 0x3FFF) {
            *buttons |= SCE_CTRL_L2;
        }
        if (SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[5])) > 0x3FFF) {
            *buttons |= SCE_CTRL_R2;
        }
    } else {
        for (const auto &binding : get_controller_bindings(emuenv)) {
            if (is_binding_pressed(controller, binding)) {
                *buttons |= binding.button;
            }
        }
    }

    auto &analog_multiplier = emuenv.cfg.controller_analog_multiplier;
    axes[0] += axis_to_axis(SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[0])), analog_multiplier);
    axes[1] += axis_to_axis(SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[1])), analog_multiplier);
    axes[2] += axis_to_axis(SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[2])), analog_multiplier);
    axes[3] += axis_to_axis(SDL_GetGamepadAxis(controller, static_cast<SDL_GamepadAxis>(axis_binds[3])), analog_multiplier);
}

static void retrieve_ctrl_data(EmuEnvState &emuenv, int port, bool is_v2, bool negative, bool from_ext_function, SceUInt32 &buttons, SceUInt8 &lx, SceUInt8 &ly, SceUInt8 &rx, SceUInt8 &ry) {
    std::lock_guard<std::mutex> guard(emuenv.ctrl.mutex);

    if (port == 0) {
        port++;
    }
    CtrlState &state = emuenv.ctrl;

    std::array<float, 4> axes{};
    axes.fill(0);

    const auto reset_axes = [&]() {
        // Re-center joysticks to (128,128). Range is (0-255,0-255).
        SceCtrlPadInputMode mode = from_ext_function ? state.input_mode_ext : state.input_mode;
        if (mode == SCE_CTRL_MODE_DIGITAL) {
            lx = 0x80;
            ly = 0x80;
            rx = 0x80;
            ry = 0x80;
        } else {
            lx = float_to_byte(axes[0]);
            ly = float_to_byte(axes[1]);
            rx = float_to_byte(axes[2]);
            ry = float_to_byte(axes[3]);
        }
        if (negative)
            buttons ^= ~0;
    };

    if (emuenv.overlay_input_intercepted.load(std::memory_order_relaxed) || emuenv.drop_inputs) {
        reset_axes();
        return;
    }

    if (emuenv.cfg.current_config.pstv_mode) {
        if (port == 1) {
            apply_keyboard(&buttons, axes.data(), is_v2, emuenv);
        }
        for (const auto &[_, controller] : state.controllers) {
            if (controller.port + 1 == port) {
                // sceCtrl ports are 1-based and SDL_GameController index is 0-based. Need to convert.
                apply_controller(emuenv, &buttons, axes.data(), controller.controller.get(), is_v2);
            }
        }
    } else if (port == 1) {
        // If not in PSTV mode, every controller input is considered as a port 1 input
        apply_keyboard(&buttons, axes.data(), is_v2, emuenv);
        for (const auto &[_, controller] : state.controllers) {
            apply_controller(emuenv, &buttons, axes.data(), controller.controller.get(), is_v2);
        }
    }

    reset_axes();
}

SceUInt32 ctrl_peek_buttons(EmuEnvState &emuenv, int port) {
    SceUInt32 buttons = 0;
    SceUInt8 lx, ly, rx, ry;
    retrieve_ctrl_data(emuenv, port, false, false, false, buttons, lx, ly, rx, ry);
    return buttons;
}

bool ctrl_all_buttons_released(EmuEnvState &emuenv) {
    for (int port = 0; port < 5; ++port) {
        SceUInt32 buttons = 0;
        SceUInt8 lx, ly, rx, ry;
        retrieve_ctrl_data(emuenv, port, true, false, true, buttons, lx, ly, rx, ry);
        if (buttons != 0)
            return false;
    }
    return true;
}

void ctrl_request_active_process_id(EmuEnvState &emuenv, SceUID process_id) {
    if (process_id <= 0)
        process_id = -1;
    auto &state = emuenv.ctrl;
    std::lock_guard lock(state.mutex);
    state.active_process_initialized = true;
    if (process_id == state.active_process_id) {
        state.active_process_change_pending = false;
        state.pending_active_process_id = -1;
    } else {
        state.active_process_change_pending = true;
        state.pending_active_process_id = process_id;
    }
}

SceUID ctrl_active_process_id(EmuEnvState &emuenv) {
    auto &state = emuenv.ctrl;
    bool needs_initial_process = false;
    {
        const std::lock_guard lock(state.mutex);
        needs_initial_process = !state.active_process_initialized;
    }
    if (needs_initial_process) {
        const auto primary_identity = emuenv.kernel.get_process_identity(emuenv.mem);
        if (primary_identity) {
            const std::lock_guard lock(state.mutex);
            if (!state.active_process_initialized) {
                state.active_process_initialized = true;
                if (primary_identity->pid == state.active_process_id) {
                    state.active_process_change_pending = false;
                    state.pending_active_process_id = -1;
                } else {
                    state.active_process_change_pending = true;
                    state.pending_active_process_id = primary_identity->pid;
                }
            }
        }
    }

    const bool buttons_released = ctrl_all_buttons_released(emuenv);
    std::lock_guard lock(state.mutex);
    if (buttons_released) {
        const auto active_process = state.process_read_states.find(state.active_process_id);
        if (active_process != state.process_read_states.end() && active_process->second.button_intercept_pending) {
            active_process->second.button_intercept = active_process->second.pending_button_intercept;
            active_process->second.button_intercept_pending = false;
        }
        if (state.active_process_change_pending) {
            state.active_process_id = state.pending_active_process_id;
            state.pending_active_process_id = -1;
            state.active_process_change_pending = false;
        }
    }

    return state.active_process_id;
}

void update_power_ps_button(EmuEnvState &emuenv, SceUInt32 buttons) {
    constexpr auto simple_press_threshold = std::chrono::milliseconds(500);
    const bool shell_running = emuenv.ctrl.shell_session_active.load(std::memory_order_acquire);
    auto &state = emuenv.ctrl;
    const auto long_press_threshold = std::chrono::microseconds(
        state.ps_button_push_time_us.load(std::memory_order_acquire));
    const auto hold_threshold = shell_running ? long_press_threshold : simple_press_threshold;
    const std::lock_guard lock(state.power_callback_mutex);
    const bool ps_alt_press_pending = state.ps_alt_key_press_pending.exchange(false, std::memory_order_acq_rel);
    const bool pressed = (buttons & SCE_CTRL_PSBUTTON) != 0;
    const bool ps_alt_pressed = shell_running && state.ps_alt_key_pressed.load(std::memory_order_acquire);
    const bool ps_alt_screenshot_eligible = ps_alt_pressed && !state.ps_alt_press_consumed;
    const bool screenshot_combo_pressed = ((pressed || ps_alt_screenshot_eligible) && (buttons & SCE_CTRL_START));
    const bool screenshot_requested = screenshot_combo_pressed && !state.screenshot_combo_pressed;
    state.screenshot_combo_pressed = screenshot_combo_pressed;
    const auto now = std::chrono::steady_clock::now();
    if (emuenv.display.power_display_off.load(std::memory_order_acquire)) {
        state.ps_alt_callback_pending = false;
        state.ps_alt_press_consumed = false;
        if (pressed || ps_alt_press_pending) {
            emuenv.display.power_display_off.store(false, std::memory_order_release);
            state.ps_pressed = pressed;
            state.ps_hold_sent = true;
            state.ps_press_started = now;
        } else {
            state.ps_pressed = false;
            state.ps_hold_sent = false;
        }
        return;
    }
    if (emuenv.overlay_input_intercepted.load(std::memory_order_relaxed) || emuenv.drop_inputs) {
        state.ps_alt_callback_pending = false;
        state.ps_alt_press_consumed = false;
        if (!state.ps_hold_sent) {
            state.ps_pressed = false;
            state.ps_hold_sent = false;
        }
        return;
    }
    if (!shell_running) {
        state.ps_alt_callback_pending = false;
        state.ps_alt_press_consumed = false;
    } else if (ps_alt_press_pending && !screenshot_requested && !state.ps_alt_press_consumed) {
        state.ps_alt_callback_pending = true;
        state.ps_alt_press_started = now;
    }
    SceInt32 event = 0;
    if (!ps_alt_pressed) {
        if (pressed && !state.ps_pressed) {
            state.ps_press_started = now;
            state.ps_hold_sent = false;
        } else if (pressed && !state.ps_hold_sent && now - state.ps_press_started >= hold_threshold) {
            event = SCE_POWER_CB_BUTTON_PS_HOLD;
            state.ps_hold_sent = true;
        } else if (!pressed && state.ps_pressed && !state.ps_hold_sent) {
            const auto press_duration = now - state.ps_press_started;
            if (press_duration >= hold_threshold) {
                event = SCE_POWER_CB_BUTTON_PS_HOLD;
                state.ps_hold_sent = true;
            } else if (!shell_running || (press_duration >= simple_press_threshold && press_duration < long_press_threshold)) {
                event = SCE_POWER_CB_BUTTON_PS_PRESS;
            }
        }
        state.ps_pressed = pressed;
    }
    if (state.ps_alt_callback_pending && ps_alt_pressed && !state.ps_alt_press_consumed
        && now - state.ps_alt_press_started >= long_press_threshold) {
        event = SCE_POWER_CB_BUTTON_PS_HOLD;
        state.ps_alt_press_consumed = true;
    }
    if (screenshot_requested) {
        event = SCE_POWER_CB_BUTTON_PS_START_PRESS;
        state.ps_hold_sent = true;
        if (ps_alt_pressed)
            state.ps_alt_press_consumed = true;
    } else if (!ps_alt_pressed && state.ps_alt_callback_pending) {
        if (!state.ps_alt_press_consumed) {
            event = now - state.ps_alt_press_started >= long_press_threshold
                ? SCE_POWER_CB_BUTTON_PS_HOLD
                : SCE_POWER_CB_BUTTON_PS_PRESS;
        }
        state.ps_alt_callback_pending = false;
        state.ps_alt_press_consumed = false;
    } else if (!ps_alt_pressed) {
        state.ps_alt_press_consumed = false;
    }
    if (!event)
        return;
    for (auto it = state.power_callbacks.begin(); it != state.power_callbacks.end();) {
        const auto callback = emuenv.kernel.objects.find<Callback>(it->first);
        const auto owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
        if (!owner) {
            LOG_WARN("Removing Power callback {} because its owner no longer exists", it->first);
            it = state.power_callbacks.erase(it);
            continue;
        }
        if (it->second)
            owner->notify_callback(*callback, event, SCE_UID_INVALID_UID);
        ++it;
    }
}

static bool button_intercept_enabled(EmuEnvState &emuenv, SceUID active_process_id) {
    auto &state = emuenv.ctrl;
    std::lock_guard lock(state.mutex);
    const auto active_process = state.process_read_states.find(active_process_id);
    return active_process != state.process_read_states.end() && active_process->second.button_intercept;
}

int ctrl_get(const SceUID thread_id, EmuEnvState &emuenv, int port, SceCtrlData2 *pData, int count, bool negative, bool is_peek, bool is_v2, bool from_ext, const char *export_name) {
    CtrlState &state = emuenv.ctrl;
    if (port < 0 || port >= 5 || !pData || count <= 0 || count > 64)
        return RET_ERROR(SCE_CTRL_ERROR_INVALID_ARG);
    if (!emuenv.cfg.current_config.pstv_mode && port != 0)
        return RET_ERROR(SCE_CTRL_ERROR_INVALID_ARG);
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    bool is_shell_process = false;
    if (const auto caller = emuenv.kernel.get_thread(thread_id); caller && caller->cpu) {
        const auto caller_identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
        is_shell_process = caller_identity && caller_identity->is_shell();
    }

    memset(pData, 0, sizeof(SceCtrlData2) * count);
    const uint64_t vblank_rate = std::max(1, emuenv.display.active_vblank_rate.load());
    const uint64_t vblank_period_us = (1000000ULL + vblank_rate / 2) / vblank_rate;

    int nb_returned_data = 0;
    uint64_t sample_start = 0;
    SceUID active_process_id = 0;
    bool active_intercept = false;
    while (nb_returned_data == 0) {
        SceCtrlData2 live_sample{};
        const auto now = std::chrono::steady_clock::now();
        live_sample.timeStamp = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
        retrieve_ctrl_data(emuenv, port, is_v2, false, from_ext, live_sample.buttons, live_sample.lx, live_sample.ly, live_sample.rx, live_sample.ry);

        active_process_id = ctrl_active_process_id(emuenv);
        active_intercept = active_process_id > 0 && button_intercept_enabled(emuenv, active_process_id);
        const bool process_intercept = !is_shell_process && *process_id == active_process_id && active_intercept;
        uint64_t next_vcount = 0;
        {
            const std::lock_guard lock(state.mutex);
            auto &process_state = state.process_read_states[*process_id];
            auto &ring = process_state.ports[port];
            const uint64_t current_vcount = emuenv.display.vblank_count.load();
            if (!ring.has_sample || current_vcount > ring.sampled_vcount) {
                if (process_intercept)
                    live_sample.buttons |= 0x80000000U;
                else if (!is_shell_process && active_process_id > 0 && *process_id != active_process_id)
                    live_sample.buttons |= SCE_CTRL_INTERCEPTED;

                const uint64_t samples_to_add = ring.has_sample
                    ? std::min<uint64_t>(current_vcount - ring.sampled_vcount, ring.samples.size())
                    : 1;
                for (uint64_t i = 0; i < samples_to_add; ++i) {
                    SceCtrlData2 sample = live_sample;
                    sample.timeStamp -= (samples_to_add - i - 1) * vblank_period_us;
                    ring.samples[ring.write_index % ring.samples.size()] = sample;
                    ++ring.write_index;
                }
                ring.sampled_vcount = current_vcount;
                ring.has_sample = true;
                if (ring.write_index - ring.read_index > ring.samples.size())
                    ring.read_index = ring.write_index - ring.samples.size();
                if (ring.write_index - ring.read_index_ext > ring.samples.size())
                    ring.read_index_ext = ring.write_index - ring.samples.size();
            }

            if (is_peek) {
                nb_returned_data = count;
                sample_start = (ring.write_index + ring.samples.size() - count) % ring.samples.size();
            } else {
                auto &read_index = from_ext ? ring.read_index_ext : ring.read_index;
                const uint64_t available = ring.write_index - read_index;
                if (available > 0) {
                    nb_returned_data = static_cast<int>(std::min<uint64_t>(count, available));
                    sample_start = (ring.write_index + ring.samples.size() - nb_returned_data) % ring.samples.size();
                    read_index = ring.write_index;
                } else {
                    next_vcount = ring.sampled_vcount + 1;
                }
            }

            if (nb_returned_data > 0) {
                for (int i = 0; i < nb_returned_data; ++i) {
                    pData[i] = ring.samples[(sample_start + i) % ring.samples.size()];
                    SceUInt32 buttons = pData[i].buttons;
                    if (buttons & SCE_CTRL_INTERCEPTED) {
                        buttons &= 0x30000U;
                    } else if (buttons & 0x80000000U) {
                        if (from_ext)
                            buttons &= 0x7FFFFFFFU;
                        else
                            buttons = (buttons & 0x30000U) | SCE_CTRL_INTERCEPTED;
                    }
                    pData[i].buttons = negative ? ~buttons : buttons;
                }
            }
        }

        if (nb_returned_data == 0) {
            auto thread = emuenv.kernel.get_thread(thread_id);
            if (!thread)
                return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
            wait_until_vblank(emuenv, *thread, next_vcount, false);
        }
    }

    return nb_returned_data;
}

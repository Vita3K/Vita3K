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

#include <ctrl/ctrl.h>

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_haptic.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

typedef std::shared_ptr<SDL_Gamepad> GamepadPtr;
typedef std::shared_ptr<SDL_Haptic> HapticPtr;

struct Controller {
    GamepadPtr controller;
    int port; // SDL_Gamepad index
    bool has_accel;
    bool has_gyro;
    bool has_led;
    const char *name;
};

struct ControllerBinding {
    SDL_GamepadButton controller;
    uint32_t button;
};

struct SDL_GUIDComparator {
    bool operator()(const SDL_GUID &a, const SDL_GUID &b) const {
        return memcmp(&a, &b, sizeof(a)) < 0;
    }
};

typedef std::map<SDL_GUID, Controller, SDL_GUIDComparator> ControllerList;

struct VirtualKeyboardState {
    uint32_t buttons = 0;
    uint32_t buttons_ext = 0;
    float axes[4] = {};
};

struct CtrlState {
    std::mutex mutex;
    std::mutex power_callback_mutex;
    std::map<SceUID, bool> power_callbacks;
    std::atomic<bool> shell_session_active{ false };
    std::atomic<uint32_t> ps_button_push_time_us{ 1'000'000 };
    std::atomic<bool> ps_alt_key_pressed{ false };
    std::atomic<bool> ps_alt_key_press_pending{ false };
    std::chrono::steady_clock::time_point ps_press_started{};
    std::chrono::steady_clock::time_point ps_alt_press_started{};
    bool ps_pressed = false;
    bool ps_hold_sent = false;
    bool ps_alt_callback_pending = false;
    bool ps_alt_press_consumed = false;
    bool screenshot_combo_pressed = false;
    ControllerList controllers;
    int controllers_num = 0;
    float analog_multiplier = 1.0f;
    bool has_motion_support = false;
    bool free_ports[SCE_CTRL_MAX_WIRELESS_NUM] = { true, true, true, true };
    SceCtrlPadInputMode input_mode = SCE_CTRL_MODE_DIGITAL;
    SceCtrlPadInputMode input_mode_ext = SCE_CTRL_MODE_DIGITAL;
    SceUID active_process_id = -1;
    SceUID pending_active_process_id = -1;
    bool active_process_change_pending = false;
    bool active_process_initialized = false;

    struct ProcessReadState {
        struct SampleRing {
            std::array<SceCtrlData2, 64> samples{};
            uint64_t write_index = 0;
            uint64_t read_index = 0;
            uint64_t read_index_ext = 0;
            uint64_t sampled_vcount = 0;
            bool has_sample = false;
        };
        std::array<SampleRing, 5> ports{};
        bool button_intercept = false;
        bool button_intercept_pending = false;
        bool pending_button_intercept = false;
    };
    std::map<SceUID, ProcessReadState> process_read_states;

    VirtualKeyboardState keyboard_state;
    VirtualKeyboardState keyboard_press_latch;
    std::chrono::steady_clock::time_point keyboard_press_latch_until{};

    struct OverlayMouseState {
        std::atomic<float> x{ 0.f };
        std::atomic<float> y{ 0.f };
        std::atomic<bool> pressed{ false };
    };
    OverlayMouseState overlay_mouse;

    void reset_runtime() {
        // These fields track host devices, not guest runtime state. Keep the
        // connected gamepads open across app shutdown so the frontend can
        // continue polling them without waiting for another SDL add event.
        input_mode = SCE_CTRL_MODE_DIGITAL;
        input_mode_ext = SCE_CTRL_MODE_DIGITAL;
        power_callbacks.clear();
        shell_session_active.store(false, std::memory_order_relaxed);
        ps_button_push_time_us.store(1'000'000, std::memory_order_relaxed);
        ps_alt_key_pressed.store(false, std::memory_order_relaxed);
        ps_alt_key_press_pending.store(false, std::memory_order_relaxed);
        ps_press_started = {};
        ps_alt_press_started = {};
        ps_pressed = false;
        ps_hold_sent = false;
        ps_alt_callback_pending = false;
        ps_alt_press_consumed = false;
        screenshot_combo_pressed = false;
        active_process_id = -1;
        pending_active_process_id = -1;
        active_process_change_pending = false;
        active_process_initialized = false;
        process_read_states.clear();
        keyboard_state = {};
        keyboard_press_latch = {};
        keyboard_press_latch_until = {};
        overlay_mouse.x.store(0.f, std::memory_order_relaxed);
        overlay_mouse.y.store(0.f, std::memory_order_relaxed);
        overlay_mouse.pressed.store(false, std::memory_order_relaxed);
    }
};

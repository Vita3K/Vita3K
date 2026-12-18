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

#include <config/state.h>
#include <ctrl/state.h>
#include <dialog/state.h>
#include <display/functions.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <kernel/state.h>
#include <touch/functions.h>
#include <touch/state.h>
#include <touch/touch.h>

#include <renderer/state.h>

#include <SDL3/SDL_events.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

void set_rear_touchscreen(TouchState &state, bool is_back) {
    state.touchscreen_port = static_cast<SceTouchPortType>(is_back);
}

static void reset_pinch(TouchState &state) {
    state.pinch_dist = TouchState::initial_pinch_dist;
}

static bool is_common_dialog_running(const EmuEnvState &emuenv) {
    return emuenv.common_dialog.type != NO_DIALOG
        && emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING;
}

// An app can draw a frame larger than the 960x544 its screen layout is made for, for example with a patch for an
// ultrawide or a portrait screen. It still lays its UI out in a 960x544 area at the middle of the frame, so that
// area is what the touch panel has to cover.
// Takes a position along one axis (0 at one edge of the frame, 1 at the other) and returns it measured over that
// middle area instead: 0 at its edge, 1 at the other. The parts of the frame outside of it end up below 0 or above 1.
static float touch_axis_to_layout(float pos, float frame_size, float layout_size) {
    if (frame_size <= layout_size)
        return pos;
    const float margin = (frame_size - layout_size) / 2.0f;
    return (pos * frame_size - margin) / layout_size;
}

struct TouchViewport {
    float drawable_w, drawable_h;
    float x, y, w, h;
    SceIVector2 frame_size;
};

// the renderer can lay out a new frame at any time, so take the viewport and its frame size together
static TouchViewport get_touch_viewport(EmuEnvState &emuenv) {
    auto &display = emuenv.display;
    std::lock_guard<std::mutex> guard(display.display_info_mutex);
    return { static_cast<float>(display.viewport_drawable_w), static_cast<float>(display.viewport_drawable_h),
        display.viewport_x, display.viewport_y, display.viewport_w, display.viewport_h, display.viewport_frame_size };
}

// The reverse of touch_axis_to_layout: takes a position over the layout area and returns it over the frame.
static float layout_axis_to_frame(float pos, float frame_size, float layout_size) {
    if (frame_size <= layout_size)
        return pos;
    const float margin = (frame_size - layout_size) / 2.0f;
    return (pos * layout_size + margin) / frame_size;
}

// The same for a position over the frame, where x and y are measured against the same frame.
static SceFVector2 touch_to_layout(const TouchViewport &viewport, float x, float y) {
    return { touch_axis_to_layout(x, static_cast<float>(viewport.frame_size.x), 960.0f), touch_axis_to_layout(y, static_cast<float>(viewport.frame_size.y), 544.0f) };
}

// Turns a position over the panel (0 to 1) into the units the panel reports (0 to panel_size - 1).
// A touch outside of the layout area is moved to the nearest edge, so it can never go outside of the panel.
static uint16_t to_panel_units(float pos, float panel_size) {
    return static_cast<uint16_t>(std::clamp(pos * panel_size, 0.0f, panel_size - 1.0f));
}

static SceTouchData recover_touch_events(EmuEnvState &emuenv) {
    const auto &touch = emuenv.touch;
    SceTouchData touch_data;
    memset(&touch_data, 0, sizeof(touch_data));

    const TouchViewport viewport = get_touch_viewport(emuenv);
    for (uint8_t i = 0; i < touch.finger_count; i++) {
        touch_data.report[i].id = static_cast<uint8_t>(touch.finger_buffer[i].touchID);
        touch_data.report[i].force = touch.force_touch_enabled[touch.touchscreen_port] ? 128 : 0;

        float x = (touch.finger_buffer[i].x * viewport.drawable_w - viewport.x) / viewport.w;
        float y = (touch.finger_buffer[i].y * viewport.drawable_h - viewport.y) / viewport.h;
        const SceFVector2 layout_pos = touch_to_layout(viewport, x, y);
        touch_data.report[i].x = to_panel_units(layout_pos.x, 1920);

        if (touch.touchscreen_port == SCE_TOUCH_PORT_FRONT) {
            touch_data.report[i].y = to_panel_units(layout_pos.y, 1088);
        } else {
            touch_data.report[i].y = 108 + to_panel_units(layout_pos.y, 781);
        }
    }

    touch_data.reportNum = touch.finger_count;

    return touch_data;
}

static SceTouchData recover_touchpad_events(const EmuEnvState &emuenv) {
    const auto &touch = emuenv.touch;
    SceTouchData touch_data;
    memset(&touch_data, 0, sizeof(touch_data));

    for (uint8_t i = 0; i < touch.touchpad_finger_count; i++) {
        touch_data.report[i].id = static_cast<uint8_t>(touch.touchpad_buffer[i].which);
        touch_data.report[i].force = touch.force_touch_enabled[touch.touchscreen_port] ? 128 : 0;

        touch_data.report[i].x = static_cast<uint16_t>(touch.touchpad_buffer[i].x * 1920);
        if (touch.touchscreen_port == SCE_TOUCH_PORT_FRONT) {
            touch_data.report[i].y = static_cast<uint16_t>(touch.touchpad_buffer[i].y * 1088);
        } else {
            touch_data.report[i].y = static_cast<uint16_t>(108 + touch.touchpad_buffer[i].y * 781);
        }
    }

    touch_data.reportNum = touch.touchpad_finger_count;

    return touch_data;
}

// With stick-touch-pointer enabled, the right stick moves a pointer; holding the right trigger (R2) touches the front touchscreen and the left trigger (L2)
// the rear touchpad at that position (the Vita has no L2/R2), so games that need touch can be played with a gamepad
// that has no touchpad.
// Returns true while the front touch is pressed; x and y are normalized (0..1) on the touchscreen.
static bool update_stick_cursor(EmuEnvState &emuenv, float &x, float &y, bool &rear) {
    static float cursor_x = 0.5f;
    static float cursor_y = 0.5f;
    static auto last_update = std::chrono::steady_clock::now();
    static auto last_activity = std::chrono::steady_clock::time_point{};

    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(std::chrono::duration<float>(now - last_update).count(), 0.1f);
    last_update = now;

    // off in PlayStation TV mode, where L2 and R2 are buttons of the controller. Outside of it every controller
    // drives port 1, so every controller drives the pointer too: the most deflected right stick moves it, and R2 or
    // L2 on any of them touches.
    const bool enabled = emuenv.cfg.stick_touch_pointer && !emuenv.cfg.current_config.pstv_mode;
    bool has_gamepad = false;
    bool pressed = false;
    rear = false;
    float sx = 0.f, sy = 0.f;
    if (enabled) {
        std::lock_guard<std::mutex> lock(emuenv.ctrl.mutex);
        for (const auto &[_, controller] : emuenv.ctrl.controllers) {
            SDL_Gamepad *gamepad = controller.controller.get();
            if (!gamepad)
                continue;
            has_gamepad = true;
            const float x = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.f;
            const float y = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.f;
            if (x * x + y * y > sx * sx + sy * sy) {
                sx = x;
                sy = y;
            }
            pressed = pressed || SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16384;
            rear = rear || SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16384;
        }
    }

    if (has_gamepad) {
        constexpr float deadzone = 0.25f;
        // pixels of the 960x544 screen per second at full deflection
        constexpr float max_speed = 700.f;
        // the direction uses the real length, only the speed is capped (both axes can be at full deflection)
        const float length = std::sqrt(sx * sx + sy * sy);
        const float magnitude = std::min(length, 1.f);
        if (magnitude > deadzone) {
            // rescale past the deadzone and ease in, slow movements stay precise
            const float scaled = (magnitude - deadzone) / (1.f - deadzone);
            const float speed = scaled * scaled * max_speed * dt;
            cursor_x = std::clamp(cursor_x + sx / length * speed / 960.f, 0.f, 1.f);
            cursor_y = std::clamp(cursor_y + sy / length * speed / 544.f, 0.f, 1.f);
            last_activity = now;
        }

        if (pressed || rear)
            last_activity = now;
    }

    if (emuenv.renderer) {
        auto &r = *emuenv.renderer;
        // the overlay covers the whole frame, the pointer is on the touch layout centered in it
        const TouchViewport viewport = get_touch_viewport(emuenv);
        r.stick_cursor_x = layout_axis_to_frame(cursor_x, static_cast<float>(viewport.frame_size.x), 960.0f);
        r.stick_cursor_y = layout_axis_to_frame(cursor_y, static_cast<float>(viewport.frame_size.y), 544.0f);
        // hide the pointer when it has not been used for a while
        r.stick_cursor_visible = has_gamepad && (now - last_activity) < std::chrono::seconds(4);
    }

    x = cursor_x;
    y = cursor_y;
    return pressed;
}

void touch_vsync_update(EmuEnvState &emuenv) {
    auto &touch = emuenv.touch;
    float stick_x = 0.f, stick_y = 0.f;
    bool stick_rear = false;
    const bool stick_pressed = update_stick_cursor(emuenv, stick_x, stick_y, stick_rear);
    std::chrono::time_point<std::chrono::steady_clock> ts = std::chrono::steady_clock::now();
    uint64_t timestamp = std::chrono::duration_cast<std::chrono::microseconds>(ts.time_since_epoch()).count();

    // disable mouse support on android because the touchscreen is considered as a mouse, and this creates a mess
#ifdef __ANDROID__
    constexpr bool on_android = true;
#else
    constexpr bool on_android = false;
#endif
    // the stick contacts that are really sent, after the physical and mouse input that take precedence
    bool stick_touched[2] = { false, false };

    // on android the right stick pointer still has to reach the branch below, without mouse touch
    if (touch.finger_count > 0 || touch.touchpad_finger_count > 0 || (on_android && !stick_pressed && !stick_rear)) {
        SceTouchData touch_data = touch.is_touchpad ? recover_touchpad_events(emuenv) : recover_touch_events(emuenv);
        touch_data.timeStamp = timestamp;

        SceTouchData *buffers = touch.touch_buffers[(touch.touch_buffer_idx + 1) % MAX_TOUCH_BUFFER_SAVED];
        for (int port = 0; port < 2; port++) {
            buffers[port].status = 0;
            buffers[port].reportNum = 0;
            buffers[port].timeStamp = timestamp;
        }
        buffers[touch.touchscreen_port] = touch_data;

        // the generated (mouse or stick) contacts end here, the next one gets a new id
        touch.is_touched[SCE_TOUCH_PORT_FRONT] = false;
        touch.is_touched[SCE_TOUCH_PORT_BACK] = false;

    } else {
        const auto &ts = emuenv.touch;
        const bool allow_mouse_touch = !on_android && ts.renderer_focused && !is_common_dialog_running(emuenv);

        float mouse_x = ts.mouse_x;
        float mouse_y = ts.mouse_y;
        bool left = ts.mouse_button_left;
        bool right = ts.mouse_button_right;
        left = left || touch.pinch_modifier_enabled;

        for (int port = 0; port < 2; port++) {
            // do it for both the front and the back touchscreen
            SceTouchData *data = &touch.touch_buffers[(touch.touch_buffer_idx + 1) % MAX_TOUCH_BUFFER_SAVED][port];
            memset(data, 0, sizeof(SceTouchData));
            data->timeStamp = timestamp;

            const bool pressed = (port == SCE_TOUCH_PORT_BACK) ? right : left;
            const bool mouse_touch = pressed && allow_mouse_touch;
            // the right stick pointer touches the front screen with R2 and the rear touchpad with L2, without needing the window focus
            const bool stick_touch = !mouse_touch && ((port == SCE_TOUCH_PORT_FRONT) ? stick_pressed : stick_rear) && !is_common_dialog_running(emuenv);
            stick_touched[port] = stick_touch;
            if (mouse_touch || stick_touch) {
                if (!touch.is_touched[port]) {
                    touch.curr_touch_id[port]++;
                    // the touch id must be between 0 and 127
                    touch.curr_touch_id[port] %= 128;
                    touch.is_touched[port] = true;
                }

                const TouchViewport viewport = get_touch_viewport(emuenv);
                const SceFVector2 touch_pos_viewport = {
                    (mouse_x - viewport.x) / viewport.w,
                    (mouse_y - viewport.y) / viewport.h
                };

                // a click anywhere in the displayed frame counts, even outside of the area the layout covers
                if (stick_touch || ((touch_pos_viewport.x >= 0) && (touch_pos_viewport.y >= 0) && (touch_pos_viewport.x < 1) && (touch_pos_viewport.y < 1))) {
                    const SceFVector2 layout_pos = stick_touch ? SceFVector2{ stick_x, stick_y } : touch_to_layout(viewport, touch_pos_viewport.x, touch_pos_viewport.y);
                    data->report[data->reportNum].x = to_panel_units(layout_pos.x, 1920);
                    if (port == SCE_TOUCH_PORT_FRONT) {
                        data->report[data->reportNum].y = to_panel_units(layout_pos.y, 1088);
                    } else {
                        data->report[data->reportNum].y = 108 + to_panel_units(layout_pos.y, 781);
                    }
                    data->report[data->reportNum].id = touch.curr_touch_id[port];
                    ++data->reportNum;

                    if (touch.pinch_modifier_enabled) {
                        if (touch.pinch_velocity != 0) {
                            pinch_move(touch, touch.pinch_velocity);
                        }

                        const SceInt16 baseTouchposX = data->report[data->reportNum - 1].x;

                        data->report[data->reportNum - 1].x = baseTouchposX - touch.pinch_dist;
                        data->report[data->reportNum].x = baseTouchposX + touch.pinch_dist;
                        data->report[data->reportNum].y = data->report[data->reportNum - 1].y;
                        data->report[data->reportNum].id = data->report[data->reportNum - 1].id + 1;
                        ++data->reportNum;

                        // QOL loop pinch when going too far, this is convenient when you want multiple consecutive pinches without releasing the modifier key
                        if (data->report[data->reportNum - 1].x < baseTouchposX || data->report[data->reportNum - 2].x < 0) {
                            reset_pinch(touch);
                        }
                    }
                }

                if (!emuenv.touch.touch_mode[port]) {
                    data->reportNum = 0;
                }
            } else {
                touch.is_touched[port] = false;
            }
        }
    }

    if (emuenv.renderer) {
        emuenv.renderer->stick_cursor_pressed = stick_touched[SCE_TOUCH_PORT_FRONT];
        emuenv.renderer->stick_cursor_rear = stick_touched[SCE_TOUCH_PORT_BACK];
    }

    touch.touch_buffer_idx++;
    touch.touch_buffer_idx %= MAX_TOUCH_BUFFER_SAVED;
    touch.sample_count++;
}

void pinch_modifier(TouchState &state, bool isHold) {
    state.pinch_modifier_enabled = isHold;

    // reset pinch state when modifier key is released
    if (!isHold) {
        reset_pinch(state);
    }
}

void pinch_move(TouchState &state, float velocity) {
    state.pinch_dist += velocity * state.pinch_speed;
}

void pinch_automove(TouchState &state, float velocity) {
    state.pinch_velocity = velocity;
}

int handle_touch_event(TouchState &state, SDL_TouchFingerEvent &finger) {
    switch (finger.type) {
    case SDL_EVENT_FINGER_DOWN: {
        if (state.finger_count >= 8)
            // best we can do is clean everything
            state.finger_count = 0;

        state.finger_buffer[state.finger_count] = finger;
        state.finger_buffer[state.finger_count].touchID = state.next_touch_id;
        state.next_touch_id = (state.next_touch_id + 1) % 128;
        state.finger_count++;
        break;
    }
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED: {
        int finger_index = -1;
        for (int i = 0; i < state.finger_count; i++) {
            if (finger.fingerID == state.finger_buffer[i].fingerID) {
                finger_index = i;
            }
            if ((finger_index != -1) && ((i + 1) < state.finger_count)) {
                state.finger_buffer[i] = state.finger_buffer[i + 1];
            }
        }
        if (finger_index != -1)
            state.finger_count--;
        break;
    }

    case SDL_EVENT_FINGER_MOTION: {
        for (int i = 0; i < state.finger_count; i++) {
            if (finger.fingerID == state.finger_buffer[i].fingerID) {
                SDL_TouchID touch_id = state.finger_buffer[i].touchID;
                state.finger_buffer[i] = finger;
                state.finger_buffer[i].touchID = touch_id;
            }
        }
        break;
    }
    default:
        break;
    }

    return 0;
}

int handle_touchpad_event(TouchState &state, SDL_GamepadTouchpadEvent &touchpad) {
    switch (touchpad.type) {
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
        if (state.touchpad_finger_count >= 8) // best we can do is clean everything
            state.touchpad_finger_count = 0;

        state.touchpad_buffer[state.touchpad_finger_count] = touchpad;
        state.touchpad_buffer[state.touchpad_finger_count].which = state.next_touch_id;
        state.next_touch_id = (state.next_touch_id + 1) % 128;
        state.touchpad_finger_count++;
        break;
    case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
        for (uint32_t i = 0; i < state.touchpad_finger_count; i++) {
            if (touchpad.finger == state.touchpad_buffer[i].finger) {
                if (i < (state.touchpad_finger_count - 1))
                    state.touchpad_buffer[i] = state.touchpad_buffer[i + 1];
            }
        }
        if (state.touchpad_finger_count > 0)
            state.touchpad_finger_count--;
        break;
    case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
        for (int i = 0; i < state.touchpad_finger_count; i++) {
            if (touchpad.finger == state.touchpad_buffer[i].finger) {
                const auto touch_id = state.touchpad_buffer[i].which;
                state.touchpad_buffer[i] = touchpad;
                state.touchpad_buffer[i].which = touch_id;
            }
        }
        break;
    default:
        break;
    }

    state.is_touchpad = state.touchpad_finger_count > 0;

    return 0;
}

std::vector<SceFVector2> get_touchpad_fingers_pos(const TouchState &state, SceTouchPortType &port) {
    if (!state.is_touchpad)
        return {};

    std::vector<SceFVector2> touchpad_fingers_pos;
    touchpad_fingers_pos.reserve(state.touchpad_finger_count);
    for (int i = 0; i < state.touchpad_finger_count; i++) {
        touchpad_fingers_pos.push_back({ state.touchpad_buffer[i].x, state.touchpad_buffer[i].y });
    }

    port = state.touchscreen_port;

    return touchpad_fingers_pos;
}

int toggle_touchscreen(TouchState &state) {
    if (state.touchscreen_port == SCE_TOUCH_PORT_FRONT) {
        state.touchscreen_port = SCE_TOUCH_PORT_BACK;
    } else {
        state.touchscreen_port = SCE_TOUCH_PORT_FRONT;
    }
    return 0;
}

int touch_get(const SceUID thread_id, EmuEnvState &emuenv, const SceUInt32 &port, SceTouchData *pData, SceUInt32 nBufs, bool is_peek) {
    memset(pData, 0, sizeof(SceTouchData) * nBufs);
    // vitasdk says sceTouchGet/Peek should return 1 thru nBufs or < 0 on error
    if (emuenv.drop_inputs || emuenv.ctrl.overlay_input_intercepted.load(std::memory_order_relaxed))
        return 1;

    const int port_idx = static_cast<int>(port);

    int nb_returned_data = 1;
    if (is_peek) {
        if (emuenv.touch.touch_mode[port])
            nb_returned_data = nBufs;
        else
            nb_returned_data = 1;
    } else {
        const uint64_t current_vcount = emuenv.display.vblank_count.load();
        if (current_vcount <= emuenv.touch.last_vcount[port_idx]) {
            // sceTouchRead is blocking, wait for the next vsync for the buffer to be updated
            auto thread = emuenv.kernel.get_thread(thread_id);

            wait_until_vblank(emuenv, *thread, emuenv.touch.last_vcount[port_idx] + 1, false);
        }
        emuenv.touch.last_vcount[port_idx] = emuenv.display.vblank_count.load();
        // the panel is sampled at 60 Hz, so above that a vblank can come without a new sample
        // the read still only waits for a vblank, so an app that reads the panel every frame is not held to 60 FPS
        // return what was sampled since the last read, clamped to 1 and not 0
        const uint64_t sample_count = emuenv.touch.sample_count;
        const uint64_t new_samples = sample_count - emuenv.touch.last_sample_count[port_idx];
        nb_returned_data = std::max<int>(1, static_cast<int>(std::min<uint64_t>(nBufs, new_samples)));
        emuenv.touch.last_sample_count[port_idx] = sample_count;
    }

    int corr_buffer_idx;
    if (is_peek) {
        corr_buffer_idx = emuenv.touch.touch_buffer_idx;
    } else {
        // give the oldest buffer first
        corr_buffer_idx = (emuenv.touch.touch_buffer_idx - nb_returned_data + 1 + MAX_TOUCH_BUFFER_SAVED) % MAX_TOUCH_BUFFER_SAVED;
    }
    for (int32_t i = 0; i < nb_returned_data; i++) {
        pData[i] = emuenv.touch.touch_buffers[corr_buffer_idx][port_idx];
        if (emuenv.touch.force_touch_enabled[port_idx]) {
            for (int32_t j = 0; j < pData[i].reportNum; j++) {
                pData[i].report[j].force = 128;
            }
        }
        // if peek, repeat the last buffer
        if (!is_peek) {
            corr_buffer_idx++;
            corr_buffer_idx %= MAX_TOUCH_BUFFER_SAVED;
        }
    }

    assert(nb_returned_data != 0);
    return nb_returned_data;
}

void touch_set_force_mode(TouchState &state, int port, bool mode) {
    state.force_touch_enabled[port] = mode;
}

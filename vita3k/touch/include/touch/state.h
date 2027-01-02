#pragma once

#include <SDL3/SDL_events.h>

#include <touch/touch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

struct MemState;

struct TouchRegionRect {
    SceInt16 x = 0;
    SceInt16 y = 0;
    SceInt16 width = 0;
    SceInt16 height = 0;
};
static_assert(sizeof(TouchRegionRect) == 8);

struct TouchRegionState {
    TouchRegionRect rect{};
    SceUInt32 attr = 0;
    bool active = false;
};

struct TouchReportOwner {
    SceUID pid = -1;
    SceInt8 region = -1;
    SceUInt32 attr = 0;
};

using TouchReportOwners = std::array<TouchReportOwner, SCE_TOUCH_MAX_REPORT>;
using TouchSampleOwners = std::array<TouchReportOwners, SCE_TOUCH_PORT_MAX_NUM>;

struct TouchProcessState {
    SceUInt32 privilege = 0;
    std::array<SceTouchSamplingState, SCE_TOUCH_PORT_MAX_NUM> sampling = {
        SCE_TOUCH_SAMPLING_STATE_STOP,
        SCE_TOUCH_SAMPLING_STATE_STOP
    };
    std::array<std::array<TouchRegionState, 8>, SCE_TOUCH_PORT_MAX_NUM> regions{};
    std::array<std::array<SceInt8, 256>, SCE_TOUCH_PORT_MAX_NUM> contact_regions{};

    TouchProcessState() {
        for (auto &port_regions : contact_regions)
            port_regions.fill(-2);
        regions[SCE_TOUCH_PORT_FRONT][0] = { { 0, 0, 1920, 1088 }, 0, true };
        regions[SCE_TOUCH_PORT_BACK][0] = { { 0, 108, 1920, 782 }, 0, true };
    }
};

struct TouchProcessStateRegistry {
    std::mutex mutex;
    std::unordered_map<SceUID, TouchProcessState> processes;
    std::unordered_map<MemState *, SceUID> process_states;
};

struct TouchState {
    float mouse_x = 0;
    float mouse_y = 0;
    bool mouse_button_left = false;
    bool mouse_button_right = false;
    bool renderer_focused = false;
    SceTouchPortType touchscreen_port = SCE_TOUCH_PORT_FRONT;
    SceTouchData touch_buffers[MAX_TOUCH_BUFFER_SAVED][2] = {};
    std::array<TouchSampleOwners, MAX_TOUCH_BUFFER_SAVED> report_owners{};
    int touch_buffer_idx = 0;
    bool is_touchpad = false;
    SDL_TouchFingerEvent finger_buffer[8] = {};
    SDL_GamepadTouchpadEvent touchpad_buffer[8] = {};
    uint8_t finger_count = 0;
    uint8_t touchpad_finger_count = 0;
    bool is_touched[2] = { false, false };
    int curr_touch_id[2] = { 0, 0 };
    int next_touch_id = 1;
    std::array<int32_t, 16> process_priorities{};
    uint32_t process_priority_count = 0;
    bool process_priority_enabled = false;
    std::mutex process_priority_mutex;
    uint64_t last_vcount[2] = { 0, 0 };
    // how many times the panel was sampled, and how many of those each port has already returned
    std::atomic<uint64_t> sample_count{ 0 };
    uint64_t last_sample_count[2] = { 0, 0 };
    bool force_touch_enabled[2] = { false, false };
    bool pinch_modifier_enabled = false;
    float pinch_velocity = 0.f;
    bool old_pinch_behavior = false;
    static constexpr SceInt16 initial_pinch_dist = 300;
    SceInt16 pinch_dist = initial_pinch_dist;
    SceInt16 pinch_speed = 40;

    void reset_runtime() {
        mouse_x = 0.f;
        mouse_y = 0.f;
        mouse_button_left = false;
        mouse_button_right = false;
        // Window focus belongs to the frontend and can outlive an app session.
        touchscreen_port = SCE_TOUCH_PORT_FRONT;
        std::fill_n(touch_buffers[0], MAX_TOUCH_BUFFER_SAVED * 2, SceTouchData{});
        for (auto &sample_owners : report_owners) {
            for (auto &port_owners : sample_owners)
                port_owners.fill({});
        }
        touch_buffer_idx = 0;
        is_touchpad = false;
        std::fill_n(finger_buffer, 8, SDL_TouchFingerEvent{});
        std::fill_n(touchpad_buffer, 8, SDL_GamepadTouchpadEvent{});
        finger_count = 0;
        touchpad_finger_count = 0;
        is_touched[0] = false;
        is_touched[1] = false;
        curr_touch_id[0] = 0;
        curr_touch_id[1] = 0;
        next_touch_id = 1;
        {
            const std::lock_guard lock(process_priority_mutex);
            process_priorities.fill(0);
            process_priority_count = 0;
            process_priority_enabled = false;
        }
        last_vcount[0] = 0;
        last_vcount[1] = 0;
        sample_count = 0;
        last_sample_count[0] = 0;
        last_sample_count[1] = 0;
        force_touch_enabled[0] = false;
        force_touch_enabled[1] = false;
        pinch_modifier_enabled = false;
        pinch_velocity = 0.f;
        old_pinch_behavior = false;
        pinch_dist = initial_pinch_dist;
        pinch_speed = 40;
    }
};

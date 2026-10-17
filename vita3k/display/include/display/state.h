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

#include <display/types.h>
#include <kernel/types.h>
#include <mem/ptr.h>
#include <util/types.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

inline constexpr uint32_t SCE_DISPLAY_PIXELFORMAT_A2B10G10R10 = 0x60800000U;

struct DisplayFrameInfo {
    Ptr<const void> base;
    uint32_t pitch = 0;
    uint32_t pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    SceIVector2 image_size = { 0, 0 };
    SceUID owner_pid = 0;
    std::shared_ptr<const std::vector<uint8_t>> software_pixels;
};

struct KernelState;
struct DisplayMergeConfig {
    uint32_t setting = 128;
    uint32_t alpha = 256;
};

struct DisplayState {
    // the renderer writes these under display_info_mutex, with the size of the frame they were laid out for
    int viewport_drawable_w = 0;
    int viewport_drawable_h = 0;
    float viewport_x = 0;
    float viewport_y = 0;
    float viewport_w = 0;
    float viewport_h = 0;
    SceIVector2 viewport_frame_size = { 0, 0 };

    std::mutex display_info_mutex;
    // The primary process's last framebuffer, retained while another process is selected.
    DisplayFrameInfo sce_frame;
    std::optional<DisplayFrameInfo> pending_primary_frame;
    uint64_t pending_primary_frame_vblank = 0;
    // The frame currently selected for presentation; secondary frames can replace it while active.
    DisplayFrameInfo next_rendered_frame;
    // Optional software frame composed behind the selected display frame.
    DisplayFrameInfo background_frame;
    SceUID active_display_pid = 0;
    std::unordered_map<SceUID, DisplayFrameInfo> process_frames;
    std::unordered_map<SceUID, std::array<DisplayFrameInfo, 2>> process_frame_planes;
    std::unordered_map<SceUID, uint64_t> setframe_vblank_counts;
    DisplayMergeConfig appmgr_merge_config;
    std::array<DisplayMergeConfig, 2> merge_configs{};
    SceUID frame_buf_callback = 0;
    std::unordered_set<SceUID> frame_buf_callback_notified_pids;

    std::unique_ptr<std::thread> vblank_thread;
    std::atomic<bool> abort{ false };
    std::atomic<bool> fullscreen{ false };
    std::atomic<bool> power_display_off{ false };
    std::atomic<std::uint64_t> vblank_count{ 0 };
    // The UID of the kernel's event pulsed at each vblank, which the display waits wait on and the
    // vblank start callbacks are registered to
    SceUID vblank_event = 0;
    // vblank_count in 60Hz units, this is what the game sees through sceDisplayGetVcount
    std::atomic<std::uint64_t> vcount_60hz{ 0 };
    // the rates an app can run at, in Hz
    // never below the native rate, the touch panel and the motion sensor are sampled on vblanks and must keep their 60 Hz
    static constexpr int MIN_VBLANK_RATE = 60;
    static constexpr int MAX_VBLANK_RATE = 6000;
    // emulated vblank rate in Hz, 0 follows the refresh rate of the host screen
    std::atomic<int> vblank_rate{ 60 };
    // refresh rate of the screen the game window is on
    std::atomic<int> host_refresh_rate{ 60 };
    // the rate the vblank thread is running at right now, in Hz
    std::atomic<int> active_vblank_rate{ 60 };
    void deinit(KernelState &kernel);
};

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <display/state.h>

#include <utility>

namespace display {

inline bool submit_process_frame(DisplayState &display, SceUID pid, DisplayFrameInfo frame, uint32_t plane = 0) {
    const std::lock_guard lock(display.display_info_mutex);
    if (plane > 1)
        return false;
    display.process_frame_planes[pid][plane] = frame;
    const auto it = display.process_frames.insert_or_assign(pid, std::move(frame)).first;
    if (display.active_display_pid != pid)
        return false;
    display.background_frame = it->second;
    return true;
}

inline bool select_process_frame(DisplayState &display, SceUID pid) {
    const std::lock_guard lock(display.display_info_mutex);
    const auto previous = display.background_frame.software_pixels;
    display.active_display_pid = pid;
    const auto it = display.process_frames.find(pid);
    display.background_frame = it == display.process_frames.end() ? DisplayFrameInfo{} : it->second;
    return previous != display.background_frame.software_pixels;
}

inline bool select_primary_display_frame(DisplayState &display, SceUID pid) {
    const std::lock_guard lock(display.display_info_mutex);
    // The primary process uses sce_frame; process_frames holds secondary software snapshots.
    const bool changed = display.active_display_pid != pid
        || display.next_rendered_frame.base != display.sce_frame.base
        || display.next_rendered_frame.software_pixels != display.sce_frame.software_pixels
        || display.background_frame.base || display.background_frame.software_pixels;
    display.active_display_pid = pid;
    display.next_rendered_frame = display.sce_frame;
    display.background_frame = {};
    return changed;
}

inline bool clear_process_frame(DisplayState &display, SceUID pid) {
    const std::lock_guard lock(display.display_info_mutex);
    display.process_frames.erase(pid);
    display.process_frame_planes.erase(pid);
    if (display.active_display_pid != pid || !display.background_frame.software_pixels)
        return false;
    display.background_frame = {};
    return true;
}

} // namespace display
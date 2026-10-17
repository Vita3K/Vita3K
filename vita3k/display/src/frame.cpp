// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <display/guest_frame.h>
#include <display/process_frames.h>
#include <mem/functions.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <span>
#include <utility>

namespace display {

bool capture_software_frame(MemState &mem, DisplayFrameInfo &frame) {
    if (!frame.base || frame.image_size.x <= 0 || frame.image_size.y <= 0
        || frame.image_size.x > 1920 || frame.image_size.y > 1088
        || frame.pitch < static_cast<uint32_t>(frame.image_size.x))
        return false;

    const uint64_t row_size = uint64_t(frame.image_size.x) * sizeof(uint32_t);
    const uint64_t stride = uint64_t(frame.pitch) * sizeof(uint32_t);
    const uint64_t source_size = (uint64_t(frame.image_size.y) - 1) * stride + row_size;
    const uint64_t output_size = uint64_t(frame.image_size.y) * row_size;
    if (source_size > std::numeric_limits<uint32_t>::max()
        || output_size > std::numeric_limits<uint32_t>::max()
        || uint64_t(frame.base.address()) + source_size > (uint64_t{ 1 } << 32))
        return false;

    const GuestMemoryRange range{ frame.base.address(), static_cast<uint32_t>(source_size) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return false;
    struct PinGuard {
        MemState &mem;
        uint64_t pin;
        ~PinGuard() { unpin_guest_memory(mem, pin); }
    } guard{ mem, pin };

    auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(output_size));
    for (uint32_t y = 0; y < static_cast<uint32_t>(frame.image_size.y); ++y) {
        uint32_t copied = 0;
        const Address row = static_cast<Address>(uint64_t(frame.base.address()) + uint64_t(y) * stride);
        while (copied < row_size) {
            const Address current = row + copied;
            const uint32_t count = std::min(static_cast<uint32_t>(row_size) - copied, uint32_t(4096 - current % 4096));
            std::memcpy(pixels->data() + size_t(y) * static_cast<size_t>(row_size) + copied,
                Ptr<const uint8_t>(current).get(mem), count);
            copied += count;
        }
    }
    frame.software_pixels = std::move(pixels);
    return true;
}

bool submit_process_frame(DisplayState &display, SceUID pid, DisplayFrameInfo frame, uint32_t plane, std::optional<bool> next_vblank) {
    const std::lock_guard lock(display.display_info_mutex);
    if (plane > 1)
        return false;
    if (next_vblank)
        display.setframe_vblank_counts[pid] = display.vblank_count.load() + (*next_vblank ? 1 : 0);
    display.process_frame_planes[pid][plane] = frame;
    const auto it = display.process_frames.insert_or_assign(pid, std::move(frame)).first;
    if (display.active_display_pid != pid)
        return false;
    display.background_frame = it->second;
    return true;
}

bool select_process_frame(DisplayState &display, SceUID pid) {
    const std::lock_guard lock(display.display_info_mutex);
    const auto previous = display.background_frame.software_pixels;
    display.active_display_pid = pid;
    const auto it = display.process_frames.find(pid);
    display.background_frame = it == display.process_frames.end() ? DisplayFrameInfo{} : it->second;
    return previous != display.background_frame.software_pixels;
}

bool select_primary_display_frame(DisplayState &display, SceUID pid) {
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

bool clear_process_frame(DisplayState &display, SceUID pid) {
    const std::lock_guard lock(display.display_info_mutex);
    display.process_frames.erase(pid);
    display.process_frame_planes.erase(pid);
    display.setframe_vblank_counts.erase(pid);
    if (display.active_display_pid != pid || !display.background_frame.software_pixels)
        return false;
    display.background_frame = {};
    return true;
}

} // namespace display

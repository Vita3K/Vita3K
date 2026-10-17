// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <display/state.h>
#include <optional>

namespace display {

bool submit_process_frame(DisplayState &display, SceUID pid, DisplayFrameInfo frame, uint32_t plane = 0, std::optional<bool> next_vblank = std::nullopt);
bool select_process_frame(DisplayState &display, SceUID pid);
bool select_primary_display_frame(DisplayState &display, SceUID pid);
bool clear_process_frame(DisplayState &display, SceUID pid);

} // namespace display

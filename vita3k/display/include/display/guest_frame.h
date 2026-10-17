// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <display/state.h>

namespace display {

// Keep the pitched guest range pinned until its visible pixels are copied.
bool capture_software_frame(MemState &mem, DisplayFrameInfo &frame);

} // namespace display

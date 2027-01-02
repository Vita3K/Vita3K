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

#include <cheat/cheat.h>

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Segment of a loaded module a `$B2` code makes addresses relative to, `size` 0 when absent.
struct CheatModuleSegment {
    uint32_t address = 0;
    uint32_t size = 0;
};

struct CheatModule {
    std::string name;
    // As many as `SceKernelModuleInfo` has.
    std::array<CheatModuleSegment, 4> segments;
};

struct CheatState {
    // Guards every member below, the vblank thread reads while the GUI thread toggles cheats.
    mutable std::mutex mutex;

    bool enabled = false;

    // Cheats usually write to memory the game has not set up yet, which corrupts its allocator.
    // Waiting for the first frames is only a proxy for the game having finished its setup, a better signal is left to improve.
    std::atomic<uint32_t> frames_presented{ 0 };
    uint32_t launch_delay_frames = 60;

    void count_frame() {
        frames_presented.fetch_add(1, std::memory_order_relaxed);
    }

    // Title of the running game, set even when it has no cheat file.
    std::string title_id;

    // Buttons held at the last vblank, kept outside the mutex so that reading the pad stays cheap.
    std::atomic<uint32_t> buttons{ 0 };

    // Of the running game, compared with what the cheats were written for.
    std::string app_version;
    std::optional<uint32_t> nid;

    cheat::CheatFile file;
    std::vector<CheatModule> modules;

    bool has_cheats() const {
        return !file.cheats.empty();
    }
};

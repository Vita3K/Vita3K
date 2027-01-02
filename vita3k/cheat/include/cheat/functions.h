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

#include <cheat/state.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

struct MemState;

namespace cheat {

// Lets an ARM write ($A) drop the recompiler blocks already translated for the patched range.
using JitInvalidate = std::function<void(uint32_t address, size_t size)>;

void unload(CheatState &state);

// The `$B2` codes are checked against the modules added before this.
bool load(CheatState &state, const fs::path &cheats_dir, const std::string &title_id);

bool reload(CheatState &state, const fs::path &cheats_dir, const std::string &title_id, MemState &mem, const JitInvalidate &invalidate_jit);

// Same, but what was toggled and picked since the file was read stays as it is.
bool reload_keeping_changes(CheatState &state, const fs::path &cheats_dir, const std::string &title_id, MemState &mem, const JitInvalidate &invalidate_jit);

// Same, for the loaded game when its cheats come from `path`. Editing any game of a database moves the lines of the others.
// The values of its cheat `edited` are the ones of the file, rather than those picked before.
bool reload_edited_file(CheatState &state, const fs::path &cheats_dir, const fs::path &path, std::optional<size_t> edited, MemState &mem, const JitInvalidate &invalidate_jit);

// Writes `cheat` to the cheat file of the game, and turns it on right away when that game is running.
bool add_cheat(CheatState &state, const fs::path &cheats_dir, const std::string &title_id, const Cheat &cheat, MemState &mem, const JitInvalidate &invalidate_jit);

// Module index 0 of a `$B2` code is whichever module is registered first.
void add_module(CheatState &state, const CheatModule &module);

// Call it before load(), which warns about the cheats written for another executable.
void set_executable(CheatState &state, const std::string &app_version, std::optional<uint32_t> nid);

void set_buttons(CheatState &state, uint32_t buttons);

void apply(CheatState &state, MemState &mem, const JitInvalidate &invalidate_jit);

void set_cheat_enabled(CheatState &state, size_t index, bool enabled, MemState &mem, const JitInvalidate &invalidate_jit);

// Takes effect at the next vblank when the cheat is on.
void set_cheat_value(CheatState &state, size_t index, size_t value_index, uint32_t bits);

void set_all_cheats_enabled(CheatState &state, bool enabled, MemState &mem, const JitInvalidate &invalidate_jit);

// Mirrors the `enable-cheats` setting, turning it off restores every ARM write.
void set_enabled(CheatState &state, bool enabled, MemState &mem, const JitInvalidate &invalidate_jit);

size_t enabled_cheat_count(const CheatState &state);

// Title of the running game, empty when none is running.
std::string loaded_title_id(const CheatState &state);

// Version and NID given to set_executable().
std::pair<std::string, std::optional<uint32_t>> loaded_executable(const CheatState &state);

CheatFile snapshot(const CheatState &state);

bool save(CheatState &state);

} // namespace cheat

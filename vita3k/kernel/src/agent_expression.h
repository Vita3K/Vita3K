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

#include <cstdint>
#include <optional>
#include <vector>

struct CPUState;
struct MemState;

// Runs a GDB agent expression for a thread and returns its value, or nothing for an expression
// it can't run. Conditions only need the arithmetic, register and memory bytecodes.
// https://sourceware.org/gdb/current/onlinedocs/gdb.html/Bytecode-Descriptions.html
std::optional<int64_t> run_agent_expression(const std::vector<uint8_t> &code, MemState &mem, CPUState &cpu);

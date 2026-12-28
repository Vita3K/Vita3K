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

namespace shader::usse {
// Thanks motoharu for original reversing work.
constexpr std::uint32_t f32_constant_table_bank_0_raw[] = {
    0x00000000,
    0x00000000,
    0x3F800000,
    0x3F800000,
    0x40000000,
    0x41000000,
    0x42000000,
    0x43000000,
    0x44000000,
    0x45000000,
    0x46000000,
    0x47000000,
    0x3F000000,
    0x3E000000,
    0x3D000000,
    0x3C000000,
    0x3B000000,
    0x3A000000,
    0x39000000,
    0x38000000,
    0x402DF854,
    0x3FB504F3,
    0x40490FDB,
    0x3F490FDB,
    0x40C90FDB,
    0x41C90FDB,
    0x37800000,
    0x37800080,
    0x35D00D01, // sin(0.5) - taylor 4th term
    0x39888889, // sin(0.5) - taylor 3rd term
    0x3CAAAAAB, // sin(0.5) - taylor 2nd term
    0x3F000000, // sin(0.5) - taylor 1st term
    0x00000000,
    0x00000000,
    0x3C003C00,
    0x44004000,
    0x54005000,
    0x64006000,
    0x74007000,
    0x34003800,
    0x24002800,
    0x14001800,
    0x04000800,
    0x35E34170,
    0x39A83DA8,
    0x3E484248,
    0x4A484648,
    0x00000000,
    0x00000000,
    0x30002555,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0x7FFF7FFF,
    0x7FFF7FFF,
    0x7FFF7FFF,
    0x7FFF7FFF
};

constexpr std::uint32_t f32_constant_table_bank_1_raw[] = {
    0x00000000,
    0x3F800000,
    0x00000000,
    0x3F800000,
    0x40800000,
    0x41800000,
    0x42800000,
    0x43800000,
    0x44800000,
    0x45800000,
    0x46800000,
    0x47800000,
    0x3E800000,
    0x3D800000,
    0x3C800000,
    0x3B800000,
    0x3A800000,
    0x39800000,
    0x38800000,
    0x37800000,
    0x3EBC5AB2,
    0x3F3504F3,
    0x3FC90FDB,
    0x3EC90FDB,
    0x41490FDB,
    0x00000000,
    0x38000000,
    0x38000100,
    0x37B60B61,
    0x3B2AAAAB,
    0x3E000000,
    0x3F800000,
    0x3C000000,
    0x00000000,
    0x3C003C00,
    0x4C004800,
    0x5C005800,
    0x6C006800,
    0x00007800,
    0x2C003000,
    0x1C002000,
    0x0C001000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x36483A48,
    0x00004E48,
    0x00000000,
    0x19550C44,
    0x3C003800,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0xFFFFFFFF,
    0x7FFF7FFF,
    0x7FFF7FFF,
    0x7FFF7FFF,
    0x7FFF7FFF
};
} // namespace shader::usse

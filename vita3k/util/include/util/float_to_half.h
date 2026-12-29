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

#include <bit>
#include <cstdint>

namespace util {
/// The half float that is nearest to a number, or the even one of two that are as near
constexpr uint16_t encode_flt16(float value) {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t sign = bits >> 16 & 0x8000;
    const uint32_t magnitude = bits & 0x7FFFFFFF;
    if (magnitude > 0x7F800000)
        return 0x7E00; // NaN
    if (magnitude >= std::bit_cast<uint32_t>(65520.0f))
        return sign | 0x7C00; // infinity
    // Below this a half is a multiple of 2^-24, which is also the distance of the floats from 0.5 on
    if (magnitude < std::bit_cast<uint32_t>(0x1p-14f))
        return sign | (std::bit_cast<uint32_t>(std::bit_cast<float>(magnitude) + 0.5f) - std::bit_cast<uint32_t>(0.5f));
    return sign | (((magnitude + 0xFFF + (magnitude >> 13 & 1)) >> 13) - (112 << 10));
}

constexpr float decode_flt16(uint16_t half) {
    const uint32_t exponent = half >> 10 & 31;
    const uint32_t fraction = half & 0x3FF;
    const float magnitude = exponent == 0 ? fraction * 0x1p-24f : std::bit_cast<float>((exponent == 31 ? 255 : exponent + 112) << 23 | fraction << 13);
    return half & 0x8000 ? -magnitude : magnitude;
}
} // namespace util

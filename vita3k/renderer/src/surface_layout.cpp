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

#include <renderer/surface_layout.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>

namespace renderer::layout {

// Spreads the low 16 bits of x to the even bits
static uint32_t spread_bits(uint32_t x) {
    x &= 0x0000FFFF;
    x = (x | (x << 8)) & 0x00FF00FF;
    x = (x | (x << 4)) & 0x0F0F0F0F;
    x = (x | (x << 2)) & 0x33333333;
    x = (x | (x << 1)) & 0x55555555;
    return x;
}

static uint32_t gather_bits(uint32_t x) {
    x &= 0x55555555;
    x = (x | (x >> 1)) & 0x33333333;
    x = (x | (x >> 2)) & 0x0F0F0F0F;
    x = (x | (x >> 4)) & 0x00FF00FF;
    x = (x | (x >> 8)) & 0x0000FFFF;
    return x;
}

uint32_t swizzled_index(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    assert(std::has_single_bit(width) && std::has_single_bit(height));
    const uint32_t side = std::min(width, height);
    const uint32_t bits = std::bit_width(side) - 1;
    // Only the longer side goes past the first square, so at most one of the two is not 0
    const uint32_t square = (x >> bits) | (y >> bits);
    return (square << (2 * bits)) | (spread_bits(x & (side - 1)) << 1) | spread_bits(y & (side - 1));
}

uint32_t pixel_index(const Image &image, uint32_t x, uint32_t y) {
    switch (image.type) {
    case Type::Linear:
        return y * image.stride + x;
    case Type::Tiled:
        return tiled_index(x, y, image.stride);
    case Type::Swizzled:
        return swizzled_index(x, y, image.width, image.height);
    }
    return 0;
}

// The next number that only has bits of mask
static uint32_t next_masked(uint32_t value, uint32_t mask) {
    return (value - mask) & mask;
}

// The index of a swizzled pixel has the bits of its column and the ones of its row at different places, so each of the two
// is counted on its own
template <bool ToLinear, uint32_t bpp, typename GuestPtr, typename LinearPtr>
static void copy_swizzled(const Image &image, GuestPtr guest, LinearPtr linear, uint32_t linear_stride, const Rect &rect) {
    const uint32_t column_mask = swizzled_index(image.width - 1, 0, image.width, image.height);
    const uint32_t row_mask = swizzled_index(0, image.height - 1, image.width, image.height);
    const uint32_t first_column = swizzled_index(rect.x, 0, image.width, image.height);
    uint32_t row = swizzled_index(0, rect.y, image.width, image.height);
    for (uint32_t y = rect.y; y < rect.y + rect.height; y++) {
        LinearPtr pixel = linear + static_cast<size_t>(y) * linear_stride + static_cast<size_t>(rect.x) * bpp;
        uint32_t column = first_column;
        for (uint32_t x = 0; x < rect.width; x++) {
            GuestPtr guest_pixel = guest + static_cast<size_t>(row | column) * bpp;
            if constexpr (ToLinear)
                std::memcpy(pixel, guest_pixel, bpp);
            else
                std::memcpy(guest_pixel, pixel, bpp);
            pixel += bpp;
            column = next_masked(column, column_mask);
        }
        row = next_masked(row, row_mask);
    }
}

bool for_each_span(const Image &image, const Rect &rect, const std::function<bool(uint32_t, uint32_t)> &visit) {
    if (rect.x > image.width || rect.width > image.width - rect.x || rect.y > image.height || rect.height > image.height - rect.y)
        return false;
    if (!rect.width || !rect.height)
        return true;
    if (image.type == Type::Swizzled && (!std::has_single_bit(image.width) || !std::has_single_bit(image.height)))
        return false;
    const uint32_t x_end = rect.x + rect.width;
    const uint32_t y_end = rect.y + rect.height;
    if (image.type == Type::Swizzled) {
        const uint32_t side = std::min(image.width, image.height);
        const uint32_t bits = std::bit_width(side) - 1;
        const uint32_t count = image.width * image.height;
        uint32_t start = 0;
        uint32_t length = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t x = gather_bits(i >> 1) & (side - 1);
            uint32_t y = gather_bits(i) & (side - 1);
            const uint32_t square = (i >> (2 * bits)) << bits;
            if (image.width >= image.height)
                x |= square;
            else
                y |= square;
            if (x >= rect.x && x < x_end && y >= rect.y && y < y_end) {
                if (!length)
                    start = i;
                length++;
            } else if (length) {
                if (!visit(start, length))
                    return false;
                length = 0;
            }
        }
        return !length || visit(start, length);
    }

    for (uint32_t y = rect.y; y < y_end; y++) {
        for (uint32_t x = rect.x; x < x_end;) {
            const uint32_t length = image.type == Type::Linear ? x_end - x : std::min(TILE_SIZE - x % TILE_SIZE, x_end - x);
            if (!visit(pixel_index(image, x, y), length))
                return false;
            x += length;
        }
    }
    return true;
}

// Copies the pixels of rect between guest and linear, to linear when ToLinear is true. Linear rows
// and the 32 pixel rows of a tile are contiguous in guest memory.
template <bool ToLinear, typename GuestPtr, typename LinearPtr>
static void copy(const Image &image, GuestPtr guest, LinearPtr linear, uint32_t linear_stride, const Rect &rect) {
    const uint32_t bpp = image.bytes_per_pixel;
    const auto copy_pixels = [&](uint32_t guest_index, uint32_t x, uint32_t y, uint32_t count) {
        const size_t guest_offset = static_cast<size_t>(guest_index) * bpp;
        const size_t linear_offset = static_cast<size_t>(y) * linear_stride + static_cast<size_t>(x) * bpp;
        if constexpr (ToLinear)
            std::memcpy(linear + linear_offset, guest + guest_offset, static_cast<size_t>(count) * bpp);
        else
            std::memcpy(guest + guest_offset, linear + linear_offset, static_cast<size_t>(count) * bpp);
    };

    if (image.type == Type::Swizzled) {
        // Copies of a constant size are faster
        switch (bpp) {
        case 1: return copy_swizzled<ToLinear, 1>(image, guest, linear, linear_stride, rect);
        case 2: return copy_swizzled<ToLinear, 2>(image, guest, linear, linear_stride, rect);
        case 3: return copy_swizzled<ToLinear, 3>(image, guest, linear, linear_stride, rect);
        case 4: return copy_swizzled<ToLinear, 4>(image, guest, linear, linear_stride, rect);
        case 8: return copy_swizzled<ToLinear, 8>(image, guest, linear, linear_stride, rect);
        case 16: return copy_swizzled<ToLinear, 16>(image, guest, linear, linear_stride, rect);
        }
        assert(false);
        return;
    }

    const uint32_t x_end = rect.x + rect.width;
    const uint32_t y_end = rect.y + rect.height;
    for (uint32_t y = rect.y; y < y_end; y++) {
        switch (image.type) {
        case Type::Linear:
            copy_pixels(y * image.stride + rect.x, rect.x, y, rect.width);
            break;
        case Type::Tiled:
            for (uint32_t x = rect.x; x < x_end;) {
                const uint32_t span = std::min(TILE_SIZE - x % TILE_SIZE, x_end - x);
                copy_pixels(tiled_index(x, y, image.stride), x, y, span);
                x += span;
            }
            break;
        case Type::Swizzled:
            break;
        }
    }
}

void to_linear(const Image &image, const uint8_t *guest, uint8_t *linear, uint32_t linear_stride, const Rect &rect) {
    copy<true>(image, guest, linear, linear_stride, rect);
}

void from_linear(const Image &image, uint8_t *guest, const uint8_t *linear, uint32_t linear_stride, const Rect &rect) {
    copy<false>(image, guest, linear, linear_stride, rect);
}

} // namespace renderer::layout

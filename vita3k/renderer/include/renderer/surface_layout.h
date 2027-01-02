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
#include <functional>

// Where the pixels of a guest texture, surface or transfer image are in memory, and copies between
// that layout and a linear buffer
namespace renderer::layout {

enum class Type {
    // Rows of stride pixels
    Linear,
    // Tiles of 32x32 pixels with their pixels in rows, the tiles in rows of stride / 32 tiles
    Tiled,
    // Morton order with x in the odd bits and y in the even ones, over squares of the smaller side,
    // the squares one after the other. Width and height are powers of two.
    Swizzled,
};

struct Image {
    Type type;
    uint32_t width;
    uint32_t height;
    // Pixels from the start of a row to the start of the next one, for linear and tiled images
    uint32_t stride;
    uint32_t bytes_per_pixel;
};

struct Rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

constexpr uint32_t TILE_SIZE = 32;

// The pixel index of (x, y) in a tiled image with rows of stride pixels
constexpr uint32_t tiled_index(uint32_t x, uint32_t y, uint32_t stride) {
    const uint32_t tile = (y / TILE_SIZE) * (stride / TILE_SIZE) + x / TILE_SIZE;
    return tile * TILE_SIZE * TILE_SIZE + (y % TILE_SIZE) * TILE_SIZE + x % TILE_SIZE;
}

// The pixel index of (x, y) in a swizzled image of width by height pixels
uint32_t swizzled_index(uint32_t x, uint32_t y, uint32_t width, uint32_t height);

// The pixel index of (x, y) in image
uint32_t pixel_index(const Image &image, uint32_t x, uint32_t y);

// Visits contiguous guest pixel ranges in rect. Stops if the callback returns false.
bool for_each_span(const Image &image, const Rect &rect, const std::function<bool(uint32_t, uint32_t)> &visit);

// Copies the pixels of rect from guest, laid out as image says, to linear, where pixel (x, y) is at
// y * linear_stride + x * bytes_per_pixel
void to_linear(const Image &image, const uint8_t *guest, uint8_t *linear, uint32_t linear_stride, const Rect &rect);

// Copies the pixels of rect from linear, laid out as to_linear() writes them, to guest
void from_linear(const Image &image, uint8_t *guest, const uint8_t *linear, uint32_t linear_stride, const Rect &rect);

} // namespace renderer::layout

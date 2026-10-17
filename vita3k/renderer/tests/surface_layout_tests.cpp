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

#include <gtest/gtest.h>

#include <mem/functions.h>
#include <mem/state.h>

#include <algorithm>
#include <cstdint>
#include <vector>

using namespace renderer::layout;

namespace {

constexpr uint8_t SENTINEL = 0xA5;

// A value for byte b of pixel index i that differs between nearby pixels and bytes
uint8_t pattern(uint32_t i, uint32_t b) {
    return static_cast<uint8_t>(i * 7 + b * 31 + (i >> 8) * 13 + 1);
}

TEST(surface_layout, spans_write_to_noncontiguous_guest_pages) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const Image image{ Type::Swizzled, 256, 256, 256, 4 };
    const Rect rect{ 0, 0, 129, 173 };
    const uint32_t size = image.width * image.height * image.bytes_per_pixel;
    const uint32_t page_size = mem.host_page_size;
    const Address address = alloc(mem, std::max(size, 2 * page_size), "surface", page_size);
    ASSERT_NE(address, 0u);
    std::vector<uint8_t> external_storage(2 * page_size);
    uint8_t *external = external_storage.data() + (page_size - reinterpret_cast<uintptr_t>(external_storage.data()) % page_size) % page_size;
    ASSERT_TRUE(add_external_mapping(mem, address + page_size, page_size, external));

    std::vector<uint8_t> expected(size, SENTINEL);
    ASSERT_TRUE(write_guest_memory(mem, address, expected.data(), size));
    const std::vector<uint8_t> linear(size, 0x37);
    std::vector<uint8_t> staged(size, 0);
    from_linear(image, staged.data(), linear.data(), image.width * image.bytes_per_pixel, rect);
    from_linear(image, expected.data(), linear.data(), image.width * image.bytes_per_pixel, rect);
    ASSERT_TRUE(for_each_span(image, rect, [&](uint32_t first, uint32_t count) {
        const uint32_t offset = first * image.bytes_per_pixel;
        return write_guest_memory(mem, address + offset, staged.data() + offset, count * image.bytes_per_pixel);
    }));
    std::vector<uint8_t> actual(size);
    ASSERT_TRUE(read_guest_memory(mem, address, actual.data(), size));
    EXPECT_EQ(actual, expected);

    EXPECT_TRUE(remove_external_mapping(mem, external, page_size));
    deallocate(mem, address);
    deinit_mem(mem);
}

// The bytes a guest image of image takes, with room for the tiles a tiled image rounds up to
size_t guest_size(const Image &image) {
    switch (image.type) {
    case Type::Linear:
        return static_cast<size_t>(image.stride) * image.height * image.bytes_per_pixel;
    case Type::Tiled: {
        const size_t tile_rows = (image.height + TILE_SIZE - 1) / TILE_SIZE;
        const size_t tiles_per_row = (image.stride + TILE_SIZE - 1) / TILE_SIZE;
        return tile_rows * tiles_per_row * TILE_SIZE * TILE_SIZE * image.bytes_per_pixel;
    }
    case Type::Swizzled:
        return static_cast<size_t>(image.width) * image.height * image.bytes_per_pixel;
    }
    return 0;
}

// Fills every byte of guest with the pattern of its pixel index
std::vector<uint8_t> patterned_guest(const Image &image) {
    std::vector<uint8_t> guest(guest_size(image));
    for (size_t i = 0; i < guest.size(); i++)
        guest[i] = pattern(static_cast<uint32_t>(i / image.bytes_per_pixel), static_cast<uint32_t>(i % image.bytes_per_pixel));
    return guest;
}

} // namespace

TEST(surface_layout, spans_stop_when_a_write_fails) {
    const Image image{ Type::Tiled, 64, 32, 64, 4 };
    uint32_t calls = 0;
    EXPECT_FALSE(for_each_span(image, { 0, 0, 64, 2 }, [&](uint32_t, uint32_t) {
        return ++calls < 2;
    }));
    EXPECT_EQ(calls, 2u);
}

TEST(surface_layout, spans_reject_out_of_bounds_rectangle) {
    const Image image{ Type::Swizzled, 32, 64, 32, 4 };
    bool called = false;
    EXPECT_FALSE(for_each_span(image, { 30, 0, 4, 1 }, [&](uint32_t, uint32_t) {
        called = true;
        return true;
    }));
    EXPECT_FALSE(called);
}

TEST(surface_layout, spans_write_only_the_rectangle) {
    const Image images[] = {
        { Type::Linear, 40, 20, 48, 4 },
        { Type::Tiled, 70, 50, 96, 2 },
        { Type::Swizzled, 64, 32, 64, 4 },
        { Type::Swizzled, 32, 64, 32, 2 },
    };
    const Rect rects[] = { { 0, 0, 1, 1 }, { 1, 3, 20, 9 }, { 30, 1, 4, 2 }, { 5, 0, 1, 17 } };
    for (const Image &image : images) {
        const uint32_t linear_stride = image.width * image.bytes_per_pixel;
        std::vector<uint8_t> linear(static_cast<size_t>(linear_stride) * image.height, 0x37);
        for (const Rect &rect : rects) {
            if (rect.x + rect.width > image.width || rect.y + rect.height > image.height)
                continue;
            std::vector<uint8_t> staged(guest_size(image), 0);
            from_linear(image, staged.data(), linear.data(), linear_stride, rect);

            std::vector<uint8_t> actual = patterned_guest(image);
            std::vector<uint8_t> expected = actual;
            from_linear(image, expected.data(), linear.data(), linear_stride, rect);
            ASSERT_TRUE(for_each_span(image, rect, [&](uint32_t first, uint32_t count) {
                const size_t offset = static_cast<size_t>(first) * image.bytes_per_pixel;
                const size_t size = static_cast<size_t>(count) * image.bytes_per_pixel;
                if (offset + size > actual.size())
                    return false;
                std::copy_n(staged.begin() + offset, size, actual.begin() + offset);
                return true;
            }));
            EXPECT_EQ(actual, expected);
        }
    }
}

// 32x32 tiles in rows of stride / 32, as a 96x64 surface with a stride of 128 writes them
TEST(surface_layout, tiled_index_uses_stride) {
    EXPECT_EQ(tiled_index(0, 0, 128), 0u);
    EXPECT_EQ(tiled_index(31, 0, 128), 31u);
    EXPECT_EQ(tiled_index(0, 1, 128), 32u);
    EXPECT_EQ(tiled_index(32, 0, 128), 1024u);
    EXPECT_EQ(tiled_index(0, 32, 128), 4u * 1024);
    EXPECT_EQ(tiled_index(95, 63, 128), (4u + 2) * 1024 + 31 * 32 + 31);
    // A stride that isn't a multiple of 32 is rounded down
    EXPECT_EQ(tiled_index(0, 32, 40), 1024u);
    EXPECT_EQ(tiled_index(0, 32, 72), 2u * 1024);
}

// Morton order with y in bit 0, and the squares of the shorter side one after the other
TEST(surface_layout, swizzled_index_is_morton_y_first) {
    EXPECT_EQ(swizzled_index(0, 1, 4, 4), 1u);
    EXPECT_EQ(swizzled_index(1, 0, 4, 4), 2u);
    EXPECT_EQ(swizzled_index(1, 1, 4, 4), 3u);
    EXPECT_EQ(swizzled_index(2, 0, 4, 4), 8u);
    EXPECT_EQ(swizzled_index(3, 3, 4, 4), 15u);
    // 64x32: the second 32x32 square follows the first
    EXPECT_EQ(swizzled_index(32, 0, 64, 32), 1024u);
    EXPECT_EQ(swizzled_index(33, 1, 64, 32), 1024u + 3);
    // 32x64 and 128x16
    EXPECT_EQ(swizzled_index(0, 32, 32, 64), 1024u);
    EXPECT_EQ(swizzled_index(16, 0, 128, 16), 256u);
    EXPECT_EQ(swizzled_index(127, 15, 128, 16), 7u * 256 + 255);
}

// Every pixel index is taken once
TEST(surface_layout, swizzled_index_is_a_permutation) {
    for (const auto [width, height] : { std::pair{ 1u, 1u }, { 8u, 8u }, { 64u, 32u }, { 16u, 128u }, { 256u, 4u } }) {
        std::vector<bool> seen(static_cast<size_t>(width) * height);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const uint32_t index = swizzled_index(x, y, width, height);
                ASSERT_LT(index, width * height);
                EXPECT_FALSE(seen[index]);
                seen[index] = true;
            }
        }
    }
}

// to_linear() puts each pixel where pixel_index() says it is in guest memory
TEST(surface_layout, to_linear_matches_pixel_index) {
    const Image images[] = {
        { Type::Linear, 40, 7, 48, 4 },
        { Type::Linear, 5, 3, 5, 3 },
        { Type::Tiled, 96, 64, 128, 4 },
        { Type::Tiled, 40, 40, 64, 2 },
        { Type::Tiled, 33, 70, 64, 8 },
        { Type::Swizzled, 64, 32, 64, 4 },
        { Type::Swizzled, 16, 128, 16, 1 },
        { Type::Swizzled, 8, 8, 8, 16 },
        { Type::Swizzled, 4, 2, 4, 3 },
    };
    for (const Image &image : images) {
        const std::vector<uint8_t> guest = patterned_guest(image);
        const uint32_t linear_stride = image.width * image.bytes_per_pixel + 4;
        std::vector<uint8_t> linear(static_cast<size_t>(linear_stride) * image.height, SENTINEL);
        to_linear(image, guest.data(), linear.data(), linear_stride, { 0, 0, image.width, image.height });
        for (uint32_t y = 0; y < image.height; y++) {
            for (uint32_t x = 0; x < image.width; x++) {
                const uint32_t index = pixel_index(image, x, y);
                for (uint32_t b = 0; b < image.bytes_per_pixel; b++)
                    ASSERT_EQ(linear[y * linear_stride + x * image.bytes_per_pixel + b], pattern(index, b))
                        << "type " << static_cast<int>(image.type) << " pixel " << x << "," << y;
            }
            // The padding at the end of a linear row stays as it was
            for (uint32_t b = image.width * image.bytes_per_pixel; b < linear_stride; b++)
                ASSERT_EQ(linear[y * linear_stride + b], SENTINEL);
        }
    }
}

// from_linear() writes only the pixels of the rectangle, and to_linear() reads them back
TEST(surface_layout, from_linear_writes_only_the_rect) {
    const Image images[] = {
        { Type::Linear, 40, 20, 48, 4 },
        { Type::Tiled, 96, 64, 128, 4 },
        { Type::Tiled, 70, 50, 96, 2 },
        { Type::Swizzled, 64, 32, 64, 4 },
        { Type::Swizzled, 32, 64, 32, 2 },
    };
    const Rect rects[] = { { 0, 0, 1, 1 }, { 1, 3, 20, 9 }, { 30, 1, 4, 2 }, { 3, 2, 30, 11 }, { 31, 31, 2, 2 }, { 5, 0, 1, 17 } };
    for (const Image &image : images) {
        for (const Rect &rect : rects) {
            if (rect.x + rect.width > image.width || rect.y + rect.height > image.height)
                continue;
            const uint32_t linear_stride = image.width * image.bytes_per_pixel;
            std::vector<uint8_t> linear(static_cast<size_t>(linear_stride) * image.height);
            for (size_t i = 0; i < linear.size(); i++)
                linear[i] = static_cast<uint8_t>(i * 5 + 3);
            const std::vector<uint8_t> before = patterned_guest(image);
            std::vector<uint8_t> guest = before;
            from_linear(image, guest.data(), linear.data(), linear_stride, rect);

            std::vector<bool> in_rect(guest.size() / image.bytes_per_pixel);
            for (uint32_t y = rect.y; y < rect.y + rect.height; y++)
                for (uint32_t x = rect.x; x < rect.x + rect.width; x++)
                    in_rect[pixel_index(image, x, y)] = true;
            for (size_t i = 0; i < guest.size(); i++) {
                if (!in_rect[i / image.bytes_per_pixel])
                    ASSERT_EQ(guest[i], before[i]) << "byte " << i << " outside the rectangle changed";
            }

            std::vector<uint8_t> back(linear.size(), SENTINEL);
            to_linear(image, guest.data(), back.data(), linear_stride, rect);
            for (uint32_t y = 0; y < image.height; y++) {
                for (uint32_t x = 0; x < image.width; x++) {
                    const bool inside = x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
                    for (uint32_t b = 0; b < image.bytes_per_pixel; b++) {
                        const size_t offset = y * linear_stride + x * image.bytes_per_pixel + b;
                        ASSERT_EQ(back[offset], inside ? linear[offset] : SENTINEL);
                    }
                }
            }
        }
    }
}

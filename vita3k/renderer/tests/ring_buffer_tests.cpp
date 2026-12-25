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

#include <vkutil/objects.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <vector>

namespace {

constexpr uint8_t SENTINEL = 0xA5;
constexpr uint32_t CAPACITY = 1024;

// A ring in host memory, followed by sentinel bytes no copy may change
struct TestRing : vkutil::HostRingBuffer {
    std::vector<uint8_t> memory;

    explicit TestRing(vk::BufferUsageFlagBits usage = vk::BufferUsageFlagBits::eIndexBuffer)
        : HostRingBuffer(usage, CAPACITY) {
        alignment = 16;
        create();
    }

    void create() override {
        memory.assign(buffer.size + CAPACITY, SENTINEL);
        buffer.mapped_data = memory.data();
        is_coherent = true;
    }

    // whether the ring holds the first size bytes of data at data_offset, and nothing was written past its end
    bool holds(const std::vector<uint8_t> &data, size_t size) const {
        return std::equal(data.begin(), data.begin() + size, memory.begin() + data_offset)
            && std::all_of(memory.begin() + buffer.size, memory.end(), [](uint8_t byte) { return byte == SENTINEL; });
    }
};

std::vector<uint8_t> pattern(size_t size) {
    std::vector<uint8_t> data(size);
    std::iota(data.begin(), data.end(), uint8_t{ 0 });
    return data;
}

} // namespace

TEST(ring_buffer, uploads_around_the_capacity) {
    for (const uint32_t size : { CAPACITY - 1, CAPACITY, CAPACITY + 1 }) {
        TestRing ring;
        const std::vector<uint8_t> data = pattern(size);
        EXPECT_TRUE(ring.allocate({}, size, data.data()));
        EXPECT_TRUE(ring.holds(data, std::min(size, CAPACITY))) << size;
    }
}

// An upload starts at an aligned offset, and at the start of the buffer when it does not fit before the end
TEST(ring_buffer, wraps_at_the_end) {
    for (const uint32_t size : { 16u, 17u }) {
        TestRing ring;
        const std::vector<uint8_t> data = pattern(size);
        EXPECT_TRUE(ring.allocate(CAPACITY - 31));
        ring.release_until(ring.get_head());
        EXPECT_TRUE(ring.allocate({}, size, data.data()));
        EXPECT_EQ(ring.data_offset, size == 16 ? CAPACITY - 16 : 0);
        EXPECT_TRUE(ring.holds(data, size)) << size;
    }
}

// One index more than the ring holds, as 33554433 U16 indices are for the 64 MiB index ring
TEST(ring_buffer, grows_for_an_oversized_index_upload) {
    for (const uint32_t index_size : { 2u, 4u }) {
        TestRing ring;
        ring.max_capacity = 4 * CAPACITY;
        const std::vector<uint8_t> data = pattern(CAPACITY + index_size);
        EXPECT_TRUE(ring.allocate({}, data.size(), data.data(), false));
        EXPECT_TRUE(ring.holds(data, data.size())) << index_size;
    }
}

TEST(ring_buffer, size_past_32_bits_is_oversized) {
    TestRing ring;
    const std::vector<uint8_t> data = pattern(CAPACITY);
    EXPECT_TRUE(ring.allocate({}, (uint64_t{ 1 } << 32) + 4, data.data()));
    EXPECT_TRUE(ring.holds(data, CAPACITY));
}

// set_uniform_buffer copies the blocks of a program one by one, also those past what allocate() could give
TEST(ring_buffer, copy_past_the_end_is_skipped) {
    TestRing ring(vk::BufferUsageFlagBits::eStorageBuffer);
    const std::vector<uint8_t> data = pattern(16);
    EXPECT_TRUE(ring.allocate(16));
    EXPECT_TRUE(ring.allocate(16));
    EXPECT_EQ(ring.data_offset, 16u);
    const uint32_t end = static_cast<uint32_t>(ring.memory.size()) - CAPACITY - ring.data_offset;

    ring.copy({}, 16, data.data(), 0);
    ring.copy({}, 16, data.data(), end - 16);
    ring.copy({}, 16, data.data(), end - 15);
    // ends at 2^32, which is 0 in 32 bits
    ring.copy({}, 16, data.data(), UINT32_MAX - 15 - ring.data_offset);
    EXPECT_TRUE(ring.holds(data, 16));
    EXPECT_TRUE(std::equal(data.begin(), data.end(), ring.memory.end() - CAPACITY - 16));
}

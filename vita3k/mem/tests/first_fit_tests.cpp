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

#include <mem/functions.h>
#include <mem/state.h>
#include <mem/util.h>

#include <gtest/gtest.h>

// An empty 16 MiB range that nothing else allocates in
struct FirstFitTest : testing::Test {
    static constexpr Address START = 0x70000000;
    static constexpr uint32_t RANGE = MiB(16);
    MemState mem;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
    }

    void TearDown() override {
        deinit_mem(mem);
    }
};

TEST_F(FirstFitTest, takes_the_lowest_aligned_hole) {
    EXPECT_EQ(allocate(mem, START, RANGE, KiB(4), 0, "a"), START);
    EXPECT_EQ(allocate(mem, START, RANGE, KiB(64), KiB(64), "b"), START + KiB(64));
    // The hole left below the aligned block comes first
    EXPECT_EQ(allocate(mem, START, RANGE, KiB(4), 0, "c"), START + KiB(4));
}

TEST_F(FirstFitTest, aligns_the_address_and_not_the_offset) {
    // The range starts 4 KiB past a 64 KiB boundary
    EXPECT_EQ(allocate(mem, START + KiB(4), RANGE - KiB(4), KiB(4), KiB(64), "a"), START + KiB(64));
}

TEST_F(FirstFitTest, rounds_to_whole_pages) {
    // A start inside a page counts from the next page, and a size takes whole pages
    EXPECT_EQ(allocate(mem, START + 1, RANGE - 1, 0x1800, 0, "a"), START + KiB(4));
    EXPECT_EQ(allocate(mem, START, RANGE, KiB(4), 0, "b"), START);
    EXPECT_EQ(allocate(mem, START + KiB(4), RANGE - KiB(4), KiB(4), 0, "c"), START + KiB(12));
}

TEST_F(FirstFitTest, stays_in_the_range) {
    EXPECT_EQ(allocate(mem, START, KiB(8), KiB(12), 0, "a"), 0U);
    // Only a whole page before the end counts
    EXPECT_EQ(allocate(mem, START, KiB(8) - 1, KiB(8), 0, "b"), 0U);
    EXPECT_EQ(allocate(mem, START, RANGE, 0, 0, "c"), 0U);
    EXPECT_EQ(allocate(mem, START, KiB(8), KiB(8), 0, "d"), START);
    // The range may end at the top of the address space
    EXPECT_EQ(allocate(mem, 0xFFFFF000, KiB(4), KiB(4), 0, "e"), 0xFFFFF000U);
}

TEST_F(FirstFitTest, frees_its_range) {
    const Address a = allocate(mem, START, RANGE, KiB(8), 0, "a");
    ASSERT_EQ(a, START);
    deallocate(mem, a);
    EXPECT_EQ(allocate(mem, START, RANGE, KiB(8), 0, "b"), START);
}

TEST_F(FirstFitTest, allocates_from_address_0) {
    // The null pages are taken at init, so the first free page past them comes back
    const Address a = allocate(mem, 0, RANGE, KiB(4), 0, "a");
    EXPECT_NE(a, 0U);
    EXPECT_EQ(a % KiB(4), 0U);
}

TEST_F(FirstFitTest, alloc_maps_aligned_memory_to_the_guest) {
    const Address a = alloc(mem, KiB(4), "a", KiB(64));
    ASSERT_NE(a, 0U);
    EXPECT_EQ(a % KiB(64), 0U);
    EXPECT_TRUE(is_writable_addr_len(mem, a, KiB(4)));
    // A size of 0 takes nothing, with an alignment too
    EXPECT_EQ(alloc(mem, 0, "b"), 0U);
    EXPECT_EQ(alloc(mem, 0, "c", KiB(64)), 0U);
}

TEST_F(FirstFitTest, finds_the_lowest_free_range) {
    using Range = std::pair<Address, uint32_t>;
    ASSERT_EQ(allocate(mem, START, RANGE, KiB(4), 0, "a"), START);
    ASSERT_EQ(allocate(mem, START, RANGE, KiB(64), KiB(64), "b"), START + KiB(64));
    const std::lock_guard<std::mutex> lock(mem.mutex);
    EXPECT_EQ(free_range_locked(mem, START, START + RANGE), Range(START + KiB(4), KiB(60)));
    // A run is cut at the end of the range, which takes in the page of its last byte
    EXPECT_EQ(free_range_locked(mem, START, START + KiB(32)), Range(START + KiB(4), KiB(28)));
    EXPECT_EQ(free_range_locked(mem, START, START + KiB(32) + 1), Range(START + KiB(4), KiB(32)));
    // A taken range has no run
    EXPECT_EQ(free_range_locked(mem, START, START + KiB(4)).second, 0U);
    EXPECT_EQ(free_range_locked(mem, START + KiB(64), START + RANGE), Range(START + KiB(128), RANGE - KiB(128)));
}

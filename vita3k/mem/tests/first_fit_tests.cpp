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
};

TEST_F(FirstFitTest, takes_the_lowest_aligned_hole) {
    EXPECT_EQ(alloc_first_fit(mem, START, RANGE, KiB(4), 0, "a"), START);
    EXPECT_EQ(alloc_first_fit(mem, START, RANGE, KiB(64), KiB(64), "b"), START + KiB(64));
    // The hole left below the aligned block comes first
    EXPECT_EQ(alloc_first_fit(mem, START, RANGE, KiB(4), 0, "c"), START + KiB(4));
}

TEST_F(FirstFitTest, aligns_the_address_and_not_the_offset) {
    // The range starts 4 KiB past a 64 KiB boundary
    EXPECT_EQ(find_free(mem, START + KiB(4), RANGE - KiB(4), KiB(4), KiB(64)), START + KiB(64));
}

TEST_F(FirstFitTest, rounds_to_whole_pages) {
    // A start inside a page counts from the next page, and a size takes whole pages
    EXPECT_EQ(alloc_first_fit(mem, START + 1, RANGE - 1, 0x1800, 0, "a"), START + KiB(4));
    EXPECT_EQ(find_free(mem, START, RANGE, KiB(4), 0), START);
    EXPECT_EQ(find_free(mem, START + KiB(4), RANGE - KiB(4), KiB(4), 0), START + KiB(12));
}

TEST_F(FirstFitTest, stays_in_the_range) {
    EXPECT_EQ(find_free(mem, START, KiB(8), KiB(8), 0), START);
    EXPECT_EQ(find_free(mem, START, KiB(8), KiB(12), 0), 0U);
    // Only a whole page before the end counts
    EXPECT_EQ(find_free(mem, START, KiB(8) - 1, KiB(8), 0), 0U);
    EXPECT_EQ(find_free(mem, START, RANGE, 0, 0), 0U);
    // The range may end at the top of the address space
    EXPECT_EQ(find_free(mem, 0xFFFFF000, KiB(4), KiB(4), 0), 0xFFFFF000U);
}

TEST_F(FirstFitTest, frees_its_range) {
    const Address a = alloc_first_fit(mem, START, RANGE, KiB(8), 0, "a");
    ASSERT_EQ(a, START);
    free(mem, a);
    EXPECT_EQ(find_free(mem, START, RANGE, KiB(8), 0), START);
}

TEST_F(FirstFitTest, allocates_from_address_0) {
    // The null pages are taken at init, so the first free page past them comes back
    const Address a = alloc(mem, KiB(4), "a", 0);
    EXPECT_NE(a, 0U);
    EXPECT_EQ(a % KiB(4), 0U);
}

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

#include <list>
#include <mem/allocator.h>
#include <mem/util.h>

#include <gtest/gtest.h>

TEST(bitmap_allocator, one_bit_allocation) {
    BitmapAllocator allocator(KiB(5));

    for (int i = 0; i < KiB(5); ++i) {
        uint32_t size = 1;
        int inoffset = 31 - i & 31;
        int bit = (allocator.words[i >> 5] & (1 << inoffset)) >> inoffset;
        ASSERT_EQ(bit, 1);
        int ret = allocator.allocate_from(i, size);
        ASSERT_EQ(ret, i);
        bit = (allocator.words[i >> 5] & (1 << inoffset)) >> inoffset;
        ASSERT_EQ(bit, 0);
    }
}

TEST(bitmap_allocator, one_bit_free_slot) {
    BitmapAllocator allocator(KiB(5));

    ASSERT_EQ(allocator.free_slot_count(0, KiB(5)), KiB(5));
    for (int i = 0; i < KiB(5); ++i) {
        uint32_t size = 1;
        ASSERT_EQ(allocator.free_slot_count(i, i + 1), 1);
        int ret = allocator.allocate_from(i, size);
        ASSERT_EQ(ret, i);
        ASSERT_EQ(size, 1);
        ASSERT_EQ(allocator.free_slot_count(i, i + 1), 0);
    }
    ASSERT_EQ(allocator.free_slot_count(0, KiB(5)), 0);
}

TEST(bitmap_allocator, free_slot_count_aligned) {
    BitmapAllocator allocator(KiB(5));

    for (int i = 0; i < KiB(5); i += 2) {
        uint32_t size = 2;
        ASSERT_EQ(allocator.free_slot_count(i, i + 2), 2);
        int ret = allocator.allocate_from(i, size);
        ASSERT_EQ(ret, i);
        ASSERT_EQ(size, 2);
        ASSERT_EQ(allocator.free_slot_count(i, i + 2), 0);
    }
}

TEST(bitmap_allocator, free_slot_count_unaligned) {
    BitmapAllocator allocator(KiB(5));

    for (int i = 0; KiB(5) - i >= 3; i += 3) {
        uint32_t size = 3;
        ASSERT_EQ(allocator.free_slot_count(i, i + 3), 3);
        int ret = allocator.allocate_from(i, size);
        ASSERT_EQ(ret, i);
        ASSERT_EQ(size, 3);
        ASSERT_EQ(allocator.free_slot_count(i, i + 3), 0);
    }
}

TEST(bitmap_allocator, allocate_at) {
    BitmapAllocator allocator(KiB(5));

    ASSERT_EQ(allocator.free_slot_count(0, KiB(5)), KiB(5));
    for (int i = 0; KiB(5) - i >= 4; i += 4) {
        uint32_t size = 4;
        ASSERT_EQ(allocator.free_slot_count(i, i + 4), 4);
        allocator.allocate_at(i, 4);
        ASSERT_EQ(allocator.free_slot_count(i, i + 4), 0);
        allocator.free(i, size);
        ASSERT_EQ(size, 4);
        ASSERT_EQ(allocator.free_slot_count(i, i + 4), 4);
    }
    ASSERT_EQ(allocator.free_slot_count(0, KiB(5)), KiB(5));
}

TEST(bitmap_allocator, alloc_32) {
    BitmapAllocator allocator(KiB(5));
    for (int i = 0; i < KiB(5); i += 32) {
        uint32_t size = 32;
        ASSERT_EQ(allocator.free_slot_count(i, i + 32), 32);
        int ret = allocator.allocate_from(i, size);
        ASSERT_EQ(ret, i);
        ASSERT_EQ(size, 32);
        ASSERT_EQ(allocator.free_slot_count(i, i + 32), 0);
    }
}

TEST(bitmap_allocator, battle_test) {
    srand(time(0));
    constexpr int MEM_SIZE = KiB(10);
    constexpr int TEST_EPOCH = KiB(1000);
    constexpr int MAX_MEM_CHUNK_SIZE = 100;

    BitmapAllocator allocator(MEM_SIZE);
    struct Page {
        int n;
        uint32_t size;
    };

    std::list<Page> pages;

    int tracked_size = MEM_SIZE;
    const auto free_any_page = [&]() {
        if (!pages.empty()) {
            auto it = pages.begin();
            allocator.free(it->n, it->size);
            tracked_size += it->size;
            pages.erase(it);
        }
    };

    for (int i = 0; i < TEST_EPOCH; ++i) {
        uint32_t size = rand() % MAX_MEM_CHUNK_SIZE + 1;
        while (allocator.free_slot_count(0, MEM_SIZE) < size) {
            free_any_page();
        }
        ASSERT_EQ(allocator.free_slot_count(0, MEM_SIZE), tracked_size);
        int offset = rand() % MEM_SIZE;
        int ret = allocator.allocate_at(offset, size);
        if (ret < 0) {
            offset = allocator.allocate_from(0, size);
        }
        if (offset >= 0) {
            tracked_size -= size;
            ASSERT_EQ(allocator.free_slot_count(offset, offset + size), 0);
            ASSERT_EQ(allocator.free_slot_count(0, MEM_SIZE), tracked_size);
            pages.push_back({ offset, size });
        } else {
            free_any_page();
        }
    }
}

// These tests are from EKA2L1 (https://github.com/EKA2L1/EKA2L1/blob/4fbd057da2a0c4f66a5c0f9dfc406c5d90f7531f/src/tests/common/allocator.cpp)
TEST(bitmap_allocator, first_fit_only_one_fit) {
    BitmapAllocator alloc(32);

    // Bitmap:              1000 0101 0001 0001 0101 0001 00[11 1]001
    alloc.words[0] = 0b10000101000100010101000100111001;

    uint32_t to_alloc = 3;
    ASSERT_EQ(alloc.allocate_from(0, to_alloc), 26);
    ASSERT_EQ(to_alloc, 3);

    // After allocate:      1000 0101 0001 0001 0101 0001 00[00 0]001
    ASSERT_EQ(alloc.words[0], 0b10000101000100010101000100000001);
}

TEST(bitmap_allocator, first_fit_multiple_fit) {
    BitmapAllocator alloc(32);

    // Bitmap 1:            1000 0[111] 1001 0001 0101 0001 0011 1001
    alloc.words[0] = 0b10000111100100010101000100111001;

    uint32_t to_alloc = 3;
    ASSERT_EQ(alloc.allocate_from(0, to_alloc), 5);
    ASSERT_EQ(to_alloc, 3);

    // After allocate:      1000 0[000] 1001 0001 0101 0001 0011 1001
    ASSERT_EQ(alloc.words[0], 0b10000000100100010101000100111001);
}

TEST(bitmap_allocator, first_fit_alloc_across) {
    BitmapAllocator alloc(64);

    alloc.words[0] = 0b111;
    alloc.words[1] = 0b11100000000000000000000000000000;

    uint32_t to_alloc = 5;
    ASSERT_EQ(alloc.allocate_from(0, to_alloc), 29);
    ASSERT_EQ(to_alloc, 5);

    ASSERT_EQ(alloc.words[0], 0);
    ASSERT_EQ(alloc.words[1], 0b00100000000000000000000000000000);
}

TEST(bitmap_allocator, skips_a_long_used_run) {
    BitmapAllocator alloc(4096);

    ASSERT_EQ(alloc.allocate_at(0, 4000), 0);
    ASSERT_EQ(alloc.allocate_from(0, 1), 4000);
    ASSERT_EQ(alloc.find_aligned(0, 4096, 8, 64), 4032);
    ASSERT_EQ(alloc.find_aligned(0, 4096, 96, 1), -1);
}

TEST(bitmap_allocator, ignores_slots_past_maximum) {
    BitmapAllocator alloc(30);

    // Bitmap:              1111 1111 1100 0000 0000 0000 0000 11|11
    //                                              max_offset ^
    alloc.words[0] = 0b1111'1111'1100'0000'0000'0000'0000'1111;

    ASSERT_EQ(alloc.allocate_from(20, 3), -1);
    ASSERT_EQ(alloc.allocate_from(20, 2), 28);
}

TEST(bitmap_allocator, count_bit_aligned) {
    BitmapAllocator alloc(32 * 3);

    // Bitmap 1: All bit on
    alloc.words[0] = 0xFFFFFFFF;

    // Bitmap 2: 12 bits on
    alloc.words[1] = 0xF00F00F0;

    // Bitmap 3: 12 bits on
    alloc.words[2] = 0x00F00F0F;

    ASSERT_EQ(alloc.free_slot_count(0, 32 * 3), 56);
    ASSERT_EQ(alloc.free_slot_count(0, 32 * 3 - 1), 55);
}

TEST(bitmap_allocator, count_unaligned) {
    BitmapAllocator alloc(32 * 3);

    // Bitmap 1: 0b11 | 0011000011
    //      ignored ^
    // 4 valid bits on
    alloc.words[0] = 0b110011000011;

    // Bitmap 2: 12 bits on
    alloc.words[1] = 0xF00F00F0;

    // Bitmap 3: 0b1010111000 | 1111
    //                          ^ ignored
    // 5 valid bits on
    alloc.words[2] = 0b10101110001111;

    // 4 valid bits + 12 bits + 5 valid bits = 21
    ASSERT_EQ(alloc.free_slot_count(22, 92), 21);
}

TEST(bitmap_allocator, find_aligned) {
    BitmapAllocator alloc(64);

    // Slots 3, 9 and 40 are allocated
    alloc.words[0] = ~(0x80000000U >> 3 | 0x80000000U >> 9);
    alloc.words[1] = ~(0x80000000U >> 8);

    ASSERT_EQ(alloc.find_aligned(0, 64, 3, 1), 0);
    // Aligned slot numbers past both allocated slots, also from a start that isn't aligned
    ASSERT_EQ(alloc.find_aligned(0, 64, 4, 4), 4);
    ASSERT_EQ(alloc.find_aligned(1, 64, 8, 4), 12);
    ASSERT_EQ(alloc.find_aligned(5, 64, 4, 8), 16);
    // Across the word boundary, and past the allocated slot of the second word
    ASSERT_EQ(alloc.find_aligned(10, 64, 30, 1), 10);
    ASSERT_EQ(alloc.find_aligned(32, 64, 9, 1), 41);
    // A fit ends at the end at most
    ASSERT_EQ(alloc.find_aligned(4, 9, 5, 1), 4);
    ASSERT_EQ(alloc.find_aligned(4, 9, 6, 1), -1);
    ASSERT_EQ(alloc.find_aligned(41, 64, 24, 1), -1);
    // An alignment of 0 steps one slot at a time
    ASSERT_EQ(alloc.find_aligned(3, 64, 2, 0), 4);
    // Nothing is taken
    ASSERT_EQ(alloc.free_slot_count(0, 64), 61);
    // A reset bitmap has no slots, and neither has one never given a size
    alloc.reset();
    ASSERT_EQ(alloc.find_aligned(0, 64, 1, 1), -1);
    ASSERT_EQ(BitmapAllocator().find_aligned(0, 64, 1, 1), -1);
}

TEST(bitmap_allocator, free_run) {
    BitmapAllocator alloc(64);

    // Slots 3, 4 and 40 are allocated
    alloc.words[0] = ~(0x80000000U >> 3 | 0x80000000U >> 4);
    alloc.words[1] = ~(0x80000000U >> 8);

    ASSERT_EQ(alloc.free_run(0, 64), std::make_pair(0U, 3U));
    // A run from an allocated slot starts at the next free one, and goes on in the next word
    ASSERT_EQ(alloc.free_run(3, 64), std::make_pair(5U, 40U));
    // A run is cut at the end of the range and at the end of the bitmap
    ASSERT_EQ(alloc.free_run(10, 32), std::make_pair(10U, 32U));
    ASSERT_EQ(alloc.free_run(60, 80), std::make_pair(60U, 64U));
    // A range of allocated slots has no run
    ASSERT_EQ(alloc.free_run(3, 5), std::make_pair(5U, 5U));
    // A reset bitmap has no slots
    alloc.reset();
    ASSERT_EQ(alloc.free_run(0, 64), std::make_pair(0U, 0U));
}

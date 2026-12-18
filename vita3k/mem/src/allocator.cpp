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

#include <mem/allocator.h>

#include <algorithm>
#include <atomic>
#include <bit>

BitmapAllocator::BitmapAllocator(const std::size_t total_bits)
    : words((total_bits >> 5) + ((total_bits % 32 != 0) ? 1 : 0), 0xFFFFFFFF)
    , max_offset(total_bits) {
}

void BitmapAllocator::set_maximum(const std::size_t total_bits) {
    const std::size_t total_after = (total_bits >> 5) + ((total_bits % 32 != 0) ? 1 : 0);

    // words appended by the resize start out fully free
    words.resize(total_after, 0xFFFF'FFFFU);

    max_offset = total_bits;
}

void BitmapAllocator::reset() {
    words.clear();
}

// Frees (or_mode) or allocates the slots in mask, atomically since free_slot_count runs without the lock
static void fill_word(std::uint32_t &word, const std::uint32_t mask, const bool or_mode) {
    if (or_mode)
        std::atomic_ref(word).fetch_or(mask, std::memory_order_relaxed);
    else
        std::atomic_ref(word).fetch_and(~mask, std::memory_order_relaxed);
}

int BitmapAllocator::force_fill(const std::uint32_t offset, const std::uint32_t size, const bool or_mode) {
    std::uint32_t *word = words.data() + (offset >> 5);
    const std::uint32_t set_bit = offset & 31;
    std::uint32_t end_bit = set_bit + size;

    if (end_bit <= 32) {
        // The bit we need to allocate is in single word
        const std::uint32_t mask = size == 32 ? 0xFFFFFFFFU : ((~(0xFFFFFFFFU >> size)) >> set_bit);

        fill_word(*word, mask, or_mode);

        return std::min<int>(size, (words.size() << 5) - set_bit);
    }

    // All the bits trails across some other words
    std::uint32_t mask = 0xFFFFFFFFU >> set_bit;

    while (end_bit > 0 && (word != words.data() + words.size())) {
        fill_word(*word, mask, or_mode);

        word += 1;
        if (end_bit < 32)
            break;
        // We only need to be careful with the first word, since it only fills
        // some first bits. We should fully fill with other word, so set the mask full
        mask = 0xFFFFFFFFU;
        end_bit -= 32;

        if (end_bit < 32) {
            mask = ~(mask >> end_bit);
        }
    }

    return std::min<int>(size, (words.size() << 5) - set_bit);
}

void BitmapAllocator::free(const std::uint32_t offset, const std::uint32_t size) {
    if (static_cast<std::size_t>(offset) >= max_offset) {
        return;
    }

    force_fill(offset, size, true);
}

int BitmapAllocator::allocate_from(const std::uint32_t start_offset, const std::uint32_t size) {
    const int offset = find_aligned(start_offset, static_cast<std::uint32_t>(max_offset), size, 1);
    if (offset >= 0)
        force_fill(static_cast<std::uint32_t>(offset), size, false);
    return offset;
}

int BitmapAllocator::allocate_at(const std::uint32_t start_offset, std::uint32_t size) {
    if (free_slot_count(start_offset, start_offset + size) != size) {
        return -1;
    }

    force_fill(start_offset, size, false);
    return 0;
}

int BitmapAllocator::free_slot_count(const std::uint32_t offset, const std::uint32_t offset_end) const {
    if (offset >= offset_end) {
        return -1;
    }

    const std::uint32_t beg_off = (offset >> 5);
    const std::uint32_t end_off = (offset_end >> 5);

    if (beg_off >= words.size()) {
        return -1;
    }

    std::uint32_t start_bit = offset;
    const std::uint32_t end_bit = end_off >= words.size() ? max_offset : offset_end;

    std::uint32_t free_count = 0;

    while (start_bit < end_bit) {
        const std::uint32_t next_end_bit = std::min<std::uint32_t>(((start_bit + 32) >> 5) << 5, end_bit);

        const int left_shift = start_bit & 31;
        const int right_shift = (31 - (next_end_bit - 1) & 31);
        const std::uint32_t word = std::atomic_ref(const_cast<std::uint32_t &>(words[start_bit >> 5])).load(std::memory_order_relaxed);
        const std::uint32_t word_to_scan = word << left_shift >> right_shift >> left_shift;
        free_count += std::popcount(word_to_scan);

        start_bit = next_end_bit;
    }

    return free_count;
}

int BitmapAllocator::last_used(const std::uint32_t offset, const std::uint32_t offset_end) const {
    // Slots are numbered from the most significant bit, and an allocated slot is a clear bit
    for (std::uint32_t end = offset_end; end > offset;) {
        const std::uint32_t first = std::max(offset, (end - 1) & ~31U);
        const std::uint32_t word = std::atomic_ref(const_cast<std::uint32_t &>(words[first >> 5])).load(std::memory_order_relaxed);
        const std::uint32_t mask = (0xFFFFFFFFU >> (first & 31)) & ~(0xFFFFFFFFU >> ((end - 1) & 31) >> 1);
        if (const std::uint32_t used = ~word & mask)
            return static_cast<int>((first & ~31U) + 31 - std::countr_zero(used));
        end = first;
    }
    return -1;
}

std::uint32_t BitmapAllocator::first_free(std::uint32_t offset, const std::uint32_t offset_end) const {
    // A free slot is a set bit, so the free slots from offset on are the set bits left of it after a shift
    while (offset < offset_end) {
        const std::uint32_t word = std::atomic_ref(const_cast<std::uint32_t &>(words[offset >> 5])).load(std::memory_order_relaxed);
        if (const std::uint32_t visible = word << (offset & 31))
            return std::min(offset + std::countl_zero(visible), offset_end);
        offset = (offset & ~31U) + 32;
    }
    return offset_end;
}

std::uint32_t BitmapAllocator::first_used(std::uint32_t offset, const std::uint32_t offset_end) const {
    // An allocated slot is a clear bit, so the inverted word finds it like first_free finds a free one
    while (offset < offset_end) {
        const std::uint32_t word = std::atomic_ref(const_cast<std::uint32_t &>(words[offset >> 5])).load(std::memory_order_relaxed);
        if (const std::uint32_t visible = ~word << (offset & 31))
            return std::min(offset + std::countl_zero(visible), offset_end);
        offset = (offset & ~31U) + 32;
    }
    return offset_end;
}

std::pair<std::uint32_t, std::uint32_t> BitmapAllocator::free_run(const std::uint32_t start, std::uint32_t end) const {
    // The slots there are, which a reset bitmap has none of
    end = static_cast<std::uint32_t>(std::min({ static_cast<std::size_t>(end), max_offset, words.size() << 5 }));
    const std::uint32_t first = first_free(start, end);
    return { first, first_used(first, end) };
}

int BitmapAllocator::find_aligned(const std::uint32_t start, const std::uint32_t end, const std::uint32_t count, const std::uint32_t align) const {
    // The slots there are, which a reset bitmap has none of
    const std::uint32_t limit = static_cast<std::uint32_t>(std::min({ static_cast<std::size_t>(end), max_offset, words.size() << 5 }));
    const std::uint64_t step = std::max(align, 1U);
    std::uint64_t base = (start + step - 1) / step * step;
    // The slots below free_end and from base on are known to be free, so each slot is looked at once
    std::uint64_t free_end = base;
    while (base < limit && limit - base >= count) {
        const std::uint64_t end_of_try = base + count;
        const int used = last_used(static_cast<std::uint32_t>(std::max(base, free_end)), static_cast<std::uint32_t>(end_of_try));
        if (used < 0)
            return static_cast<int>(base);
        // The last allocated slot of the try is the highest, so the next try starts at the first
        // aligned slot of the free run past it, found a word at a time
        free_end = end_of_try;
        const std::uint64_t next_free = first_free(static_cast<std::uint32_t>(used) + 1, limit);
        base = (next_free + step - 1) / step * step;
    }
    return -1;
}

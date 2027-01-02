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
#include <utility>
#include <vector>

struct BitmapAllocator {
    std::vector<std::uint32_t> words;
    std::size_t max_offset = 0;

protected:
    int force_fill(const std::uint32_t offset, const std::uint32_t size, const bool or_mode = false);

public:
    BitmapAllocator() = default;
    explicit BitmapAllocator(const std::size_t total_bits);

    void set_maximum(const std::size_t total_bits);

    // Takes the lowest size free slots from start_offset on, and returns the first of them or -1
    int allocate_from(const std::uint32_t start_offset, const std::uint32_t size);
    int allocate_at(const std::uint32_t start_offset, std::uint32_t size);
    void free(const std::uint32_t offset, const std::uint32_t size);
    void reset();

    // Count free bits in [offset, offset_end) (exclusive), safe while another thread allocates or frees
    int free_slot_count(const std::uint32_t offset, const std::uint32_t offset_end) const;
    // The lowest offset of count free slots in [start, end) that is a multiple of align, or -1. An
    // align of 0 counts as 1.
    int find_aligned(const std::uint32_t start, const std::uint32_t end, const std::uint32_t count, const std::uint32_t align) const;
    // The lowest run of free slots in [start, end), as its first slot and the slot after it, both the same
    // when there is none
    std::pair<std::uint32_t, std::uint32_t> free_run(const std::uint32_t start, std::uint32_t end) const;

private:
    // The last allocated slot in [offset, offset_end), or -1
    int last_used(const std::uint32_t offset, const std::uint32_t offset_end) const;
    // The first free slot in [offset, offset_end), or offset_end
    std::uint32_t first_free(std::uint32_t offset, const std::uint32_t offset_end) const;
    // The first allocated slot in [offset, offset_end), or offset_end
    std::uint32_t first_used(std::uint32_t offset, const std::uint32_t offset_end) const;
};

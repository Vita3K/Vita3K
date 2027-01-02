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

#include <kernel/idstorage.h>

#include <util/log.h>

#include <algorithm>
#include <limits>

int32_t idstorageReadLeaf(const char *export_name, std::span<const uint8_t> partition, uint32_t leaf, IdStorageLeaf &output) {
    if (leaf >= 0xfff0)
        return RET_ERROR(SCE_IDSTORAGE_ERROR_INVALID_LEAF);
    constexpr size_t leaf_size = std::tuple_size_v<IdStorageLeaf>;
    if (partition.size() < leaf_size || partition.size() % leaf_size != 0
        || partition.size() / leaf_size > std::numeric_limits<uint32_t>::max())
        return RET_ERROR(SCE_IDSTORAGE_ERROR_INVALID_ARGUMENT);

    const size_t slot_count = partition.size() / leaf_size;
    const size_t index_size = slot_count * sizeof(uint16_t);
    for (size_t slot = 0; slot < slot_count; ++slot) {
        const size_t index_offset = slot * sizeof(uint16_t);
        const uint16_t id = static_cast<uint16_t>(partition[index_offset])
            | static_cast<uint16_t>(partition[index_offset + 1] << 8);
        if (id != leaf)
            continue;
        const size_t data_offset = slot * leaf_size;
        if (data_offset < index_size)
            return RET_ERROR(SCE_IDSTORAGE_ERROR_INVALID_ARGUMENT);
        IdStorageLeaf value{};
        std::copy_n(partition.begin() + data_offset, leaf_size, value.begin());
        output = value;
        return 0;
    }
    return RET_ERROR(SCE_IDSTORAGE_ERROR_NOT_FOUND);
}

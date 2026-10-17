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

#include <array>
#include <cstdint>
#include <span>

enum IdStorageError : uint32_t {
    SCE_IDSTORAGE_ERROR_INVALID_ARGUMENT = 0x80230000u,
    SCE_IDSTORAGE_ERROR_INVALID_LEAF = 0x80230001u,
    SCE_IDSTORAGE_ERROR_NOT_FOUND = 0x80230005u
};

using IdStorageLeaf = std::array<uint8_t, 512>;

// Reads a raw partition snapshot; it does not authenticate its contents or console identity.
int32_t idstorageReadLeaf(const char *export_name, std::span<const uint8_t> partition, uint32_t leaf, IdStorageLeaf &output);

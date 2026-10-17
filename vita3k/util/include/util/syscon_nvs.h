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

#include <util/fs.h>

#include <cstdint>
#include <string>

namespace syscon_nvs {

// Logical updater sectors only; this is not an authenticated Syscon NVS dump.
constexpr uint32_t SECTOR_SIZE = 32;
constexpr uint32_t FIRST_SECTOR = 1;
constexpr uint32_t LAST_SECTOR = 20;
constexpr uint32_t UNPROGRAMMED = 0xDEADBEEF;
constexpr uint32_t OS0_SW_VERSION_SECTOR = 1;
constexpr uint32_t OS0_BANK0_SW_VERSION_OFFSET = 8;
constexpr uint32_t OS0_BANK1_SW_VERSION_OFFSET = 12;
constexpr uint32_t SYSDATA_VERSION_SECTOR = 3;
constexpr uint32_t SYSDATA_VERSION_OFFSET = 8;

enum class Status { Ok,
    Missing,
    InvalidArgument,
    InvalidData,
    IoError };

struct Result {
    Status status;
    std::string message;
    explicit operator bool() const { return status == Status::Ok; }
};

fs::path storage_path(const fs::path &vita_fs_path);
Result read_u32(const fs::path &vita_fs_path, uint32_t sector, uint32_t offset, uint32_t &value);
Result write_u32(const fs::path &vita_fs_path, uint32_t sector, uint32_t offset, uint32_t value);
Result read_os0_sw_version(const fs::path &vita_fs_path, uint32_t &version);
Result read_sysdata_version(const fs::path &vita_fs_path, uint32_t &version);
Result write_os0_sw_version(const fs::path &vita_fs_path, uint32_t version);

} // namespace syscon_nvs

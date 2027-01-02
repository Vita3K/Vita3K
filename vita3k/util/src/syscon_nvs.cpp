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

#include <util/syscon_nvs.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <span>

namespace syscon_nvs {

constexpr size_t NVS_DATA_SIZE = (LAST_SECTOR + 1) * SECTOR_SIZE;
using FileData = std::array<uint8_t, NVS_DATA_SIZE>;
static std::mutex storage_mutex;

static uint32_t get_u32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static void put_u32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = static_cast<uint8_t>(value >> (8 * i));
}

static bool path_present(const fs::path &path, std::error_code &error) {
    const auto status = fs::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) {
        error.clear();
        return false;
    }
    return !error && status.type() != fs::file_type::not_found;
}

static Result load(const fs::path &path, FileData &data, bool owns_temporary = false) {
    std::error_code error;
    const auto backup = path.parent_path() / "snvs-v1.bak";
    if (path_present(backup, error) || error)
        return { Status::IoError, "SNVS recovery file exists or cannot be inspected" };
    if (!owns_temporary && (path_present(path.parent_path() / "snvs-v1.tmp", error) || error))
        return { Status::IoError, "SNVS temporary file exists or cannot be inspected" };
    const bool exists = path_present(path, error);
    if (error)
        return { Status::IoError, "Cannot inspect SNVS file: " + error.message() };
    if (!exists)
        return { Status::Missing, "Virtual SNVS has not been initialized" };
    if (fs::is_symlink(fs::symlink_status(path, error)) || error || !fs::is_regular_file(path, error) || error)
        return { Status::IoError, "SNVS path is not a readable regular file" };
    const auto size = fs::file_size(path, error);
    if (error)
        return { Status::IoError, "Cannot inspect SNVS file size: " + error.message() };
    if (size != data.size())
        return { Status::InvalidData, "Invalid virtual SNVS file size" };
    std::ifstream input(path, std::ios::binary);
    if (!input.read(reinterpret_cast<char *>(data.data()), data.size()))
        return { Status::IoError, "Cannot read virtual SNVS file" };
    return { Status::Ok, {} };
}

static bool valid_location(uint32_t sector, uint32_t offset) {
    return sector >= FIRST_SECTOR && sector <= LAST_SECTOR && offset <= SECTOR_SIZE - 4;
}

static size_t location(uint32_t sector, uint32_t offset) {
    return sector * SECTOR_SIZE + offset;
}

struct U32Write {
    uint32_t sector;
    uint32_t offset;
    uint32_t value;
};

static Result save(const fs::path &path, FileData &data, bool exists, FILE *output) {
    std::error_code error;
    const fs::path temporary = path.parent_path() / "snvs-v1.tmp";
    const fs::path backup = path.parent_path() / "snvs-v1.bak";
    if (path_present(backup, error) || error) {
        fclose(output);
        return { Status::IoError, "SNVS recovery file exists or cannot be inspected" };
    }
    const bool written = fwrite(data.data(), 1, data.size(), output) == data.size() && fflush(output) == 0;
    const bool closed = fclose(output) == 0;
    if (!written || !closed)
        return { Status::IoError, "Cannot write virtual SNVS temporary file" };
    if (exists) {
        fs::rename(path, backup, error);
        if (error)
            return { Status::IoError, "Cannot preserve virtual SNVS: " + error.message() };
    }
    fs::rename(temporary, path, error);
    if (error) {
        const auto message = error.message();
        if (exists) {
            std::error_code restore_error;
            fs::rename(backup, path, restore_error);
            if (restore_error)
                return { Status::IoError, "Cannot install virtual SNVS: " + message + "; recovery failed: " + restore_error.message() };
        }
        return { Status::IoError, "Cannot install virtual SNVS: " + message };
    }
    if (exists) {
        fs::remove(backup, error);
        if (error)
            return { Status::IoError, "Virtual SNVS was written but its backup could not be removed: " + error.message() };
    }
    return { Status::Ok, {} };
}

fs::path storage_path(const fs::path &vita_fs_path) {
    return vita_fs_path / ".firmware_state" / "syscon-snvs-v1.bin";
}

Result read_u32(const fs::path &vita_fs_path, uint32_t sector, uint32_t offset, uint32_t &value) {
    if (!valid_location(sector, offset) || vita_fs_path.empty())
        return { Status::InvalidArgument, "Invalid virtual SNVS location or VitaFS path" };
    std::lock_guard lock(storage_mutex);
    FileData data{};
    const auto result = load(storage_path(vita_fs_path), data);
    if (result)
        value = get_u32(data.data() + location(sector, offset));
    return result;
}

static Result read_os0_sw_version(const FileData &data, uint32_t &version) {
    const uint32_t bank0 = get_u32(data.data() + location(OS0_SW_VERSION_SECTOR, OS0_BANK0_SW_VERSION_OFFSET));
    const uint32_t bank1 = get_u32(data.data() + location(OS0_SW_VERSION_SECTOR, OS0_BANK1_SW_VERSION_OFFSET));
    if (bank0 == UNPROGRAMMED || bank1 == UNPROGRAMMED)
        return { Status::Missing, "OS0 bank software version is not programmed in virtual SNVS" };
    if (bank0 == 0 || bank0 != bank1)
        return { Status::InvalidData, "OS0 bank software versions do not match in virtual SNVS" };
    version = bank0;
    return { Status::Ok, {} };
}

Result read_os0_sw_version(const fs::path &vita_fs_path, uint32_t &version) {
    if (vita_fs_path.empty())
        return { Status::InvalidArgument, "Invalid virtual SNVS location or VitaFS path" };
    std::lock_guard lock(storage_mutex);
    FileData data{};
    const auto result = load(storage_path(vita_fs_path), data);
    if (!result)
        return result;

    return read_os0_sw_version(data, version);
}

Result read_sysdata_version(const fs::path &vita_fs_path, uint32_t &version) {
    if (vita_fs_path.empty())
        return { Status::InvalidArgument, "Invalid virtual SNVS location or VitaFS path" };
    std::lock_guard lock(storage_mutex);
    FileData data{};
    const auto result = load(storage_path(vita_fs_path), data);
    if (!result)
        return result;
    const uint32_t sysdata_version = get_u32(data.data() + location(SYSDATA_VERSION_SECTOR, SYSDATA_VERSION_OFFSET));
    if (sysdata_version == UNPROGRAMMED)
        return { Status::Missing, "SYS/SA0 version is not programmed in virtual SNVS" };
    version = sysdata_version;
    return { Status::Ok, {} };
}

static Result write_values(const fs::path &vita_fs_path, std::span<const U32Write> writes) {
    if (vita_fs_path.empty() || writes.empty()
        || !std::all_of(writes.begin(), writes.end(), [](const U32Write &write) { return valid_location(write.sector, write.offset); }))
        return { Status::InvalidArgument, "Invalid virtual SNVS location or VitaFS path" };
    std::lock_guard lock(storage_mutex);
    std::error_code error;
    if (!fs::is_directory(vita_fs_path, error) || error)
        return { Status::IoError, "VitaFS directory is unavailable" };
    const auto path = storage_path(vita_fs_path);
    fs::create_directories(path.parent_path(), error);
    if (error)
        return { Status::IoError, "Cannot create virtual SNVS directory: " + error.message() };
    const auto temporary = path.parent_path() / "snvs-v1.tmp";
    FILE *output = FOPEN(temporary.c_str(), "wbx");
    if (!output)
        return { Status::IoError, "Cannot exclusively create virtual SNVS temporary file" };
    FileData data{};
    const auto result = load(path, data, true);
    if (result.status == Status::Missing) {
        std::fill_n(data.begin(), SECTOR_SIZE, 0xFF);
        for (size_t i = SECTOR_SIZE; i < NVS_DATA_SIZE; i += 4)
            put_u32(data.data() + i, UNPROGRAMMED);
    } else if (!result) {
        const bool closed = fclose(output) == 0;
        fs::remove(temporary, error);
        if (!closed || error)
            return { Status::IoError, "Cannot remove temporary file after SNVS read failure" };
        return result;
    }
    for (const auto &write : writes)
        put_u32(data.data() + location(write.sector, write.offset), write.value);
    return save(path, data, result.status == Status::Ok, output);
}

Result write_u32(const fs::path &vita_fs_path, uint32_t sector, uint32_t offset, uint32_t value) {
    const std::array writes{ U32Write{ sector, offset, value } };
    return write_values(vita_fs_path, writes);
}

Result write_os0_sw_version(const fs::path &vita_fs_path, uint32_t version) {
    if (version == 0 || version == UNPROGRAMMED)
        return { Status::InvalidArgument, "Invalid OS0 software version" };
    const std::array writes{
        U32Write{ OS0_SW_VERSION_SECTOR, OS0_BANK0_SW_VERSION_OFFSET, version },
        U32Write{ OS0_SW_VERSION_SECTOR, OS0_BANK1_SW_VERSION_OFFSET, version }
    };
    return write_values(vita_fs_path, writes);
}

} // namespace syscon_nvs

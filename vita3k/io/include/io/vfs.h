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
#include <util/types.h>

#include <array>
#include <optional>

enum class VitaIoDevice : int;

namespace vfs {

using FileBuffer = std::vector<SceUInt8>;

bool read_file(VitaIoDevice device, FileBuffer &buf, const fs::path &vita_fs_path, const fs::path &vfs_file_path);
fs::path get_app_base_path(const fs::path &vita_fs_path, const std::string &app_path);
// Host paths cannot provide decrypted PFS contents; use read_app_file for those resources.
fs::path resolve_app_path(const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path,
    const std::string &title_id = {}, bool use_appmeta = true);
bool read_app_file(FileBuffer &buf, const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path,
    const std::string &title_id = {}, bool use_shell_cache = false, const fs::path &license_file = {},
    const std::string &content_id = {}, const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt);
bool app_dir_has_entries(const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_dir_path, const std::string &title_id = {});
SceSize get_directory_used_size(const VitaIoDevice device, const std::string &vfs_path, const fs::path &vita_fs_path);
} // namespace vfs

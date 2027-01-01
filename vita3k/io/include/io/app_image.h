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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct AppImageStat {
    bool is_directory = false;
    uint64_t size = 0;
};

class AppImageFile {
public:
    virtual ~AppImageFile() = default;
    virtual uint64_t size() const = 0;
    virtual size_t read(uint64_t offset, void *data, size_t size) = 0;
};

// An app served from an image file instead of ux0:app/<title id>.
// Paths are relative to the app root, use '/' and are case insensitive.
class AppImage {
public:
    virtual ~AppImage() = default;
    virtual const fs::path &image_path() const = 0;
    virtual std::optional<AppImageStat> stat(std::string_view path) const = 0;
    virtual std::unique_ptr<AppImageFile> open(std::string_view path) const = 0;
    virtual std::optional<std::vector<std::string>> list(std::string_view path) const = 0;

    bool read_file(std::string_view path, std::vector<uint8_t> &buf) const;
    // For code that can only work on a host file. The copy is kept in cache_dir.
    fs::path extract_file(std::string_view path, const fs::path &cache_dir) const;
};

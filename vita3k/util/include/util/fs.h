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

#include <fmt/format.h>
#include <fmt/std.h>

// Boost.Filesystem used to pull in these headers, and a lot of code relies on that
#include <atomic>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#define fseek _fseeki64
#define ftell _ftelli64
#endif

namespace fs = std::filesystem;

#ifdef _WIN32
#define FOPEN(filename, params) _wfopen(filename, L##params)
#else
#define FOPEN(filename, params) fopen(filename, params)
#endif

namespace fs_utils {

/**
 * \brief  Construct a file name (optionally with an extension) to be placed in a Vita3K directory.
 * \param  base_path   The main output path for the file.
 * \param  folder_path The sub-directory/sub-directories to output to.
 * \param  file_name   The name of the file.
 * \param  extension   The extension of the file (optional)
 * \return A complete file path normalized.
 */
fs::path generic_path(const fs::path &path);

std::time_t to_time_t(fs::file_time_type time);
fs::file_time_type from_time_t(std::time_t time);

fs::path construct_file_name(const fs::path &base_path, const fs::path &folder_path, const fs::path &file_name, const fs::path &extension = "");

/**
 * \brief Convert a path to a UTF-8 string.
 * \param path path to convert
 * \return UTF-8 string
 */
std::string path_to_utf8(const fs::path &path);

/**
 * \brief Convert a UTF-8 string to a path.
 * \param str UTF-8 string to convert
 * \return path
 */
fs::path utf8_to_path(const std::string &str);

/**
 * \brief Concatenate two paths. Usable to add extension to path.
 * \param path1 First path
 * \param path2 Second path
 * \return First path + second path
 */
fs::path path_concat(const fs::path &path1, const fs::path &path2);

/**
 * \brief Store data buffer into file.
 * \param path full file name to store data
 * \param data pointer to data buffer
 * \param size size of data buffer in bytes
 */
bool dump_data(const fs::path &path, const void *data, const std::streamsize size);

bool read_data(const fs::path &path, std::vector<uint8_t> &data);
bool read_data(const fs::path &path, std::vector<int8_t> &data);
bool read_data(const fs::path &path, std::vector<char> &data);
bool copy_directory_contents(const fs::path &src_path, const fs::path &dst_path, fs::copy_options options = fs::copy_options::overwrite_existing);
// Removes a file or a directory tree like fs::remove_all, giving its directories and files write access first so read only ones go too
std::uintmax_t remove_tree(const fs::path &path, std::error_code &error);
std::uintmax_t remove_tree(const fs::path &path);

// A file one process holds at a time, for as long as the object lives. It tells the other Vita3K
// processes that what it stands for is in use.
class LockFile {
public:
    explicit LockFile(const fs::path &path);
    ~LockFile();
    LockFile(const LockFile &) = delete;
    LockFile &operator=(const LockFile &) = delete;

    bool locked() const {
        return handle != -1;
    }

private:
    std::intptr_t handle = -1;
};

} // namespace fs_utils

class Root {
    fs::path vita_fs_path;
    fs::path patch_path;
    fs::path cheat_path;
    fs::path log_path;
    fs::path config_path;
    fs::path shared_path;
    fs::path cache_path;
    fs::path static_assets_path;

public:
    void set_vita_fs_path(const fs::path &p) {
        vita_fs_path = p;
    }
    fs::path get_vita_fs_path() const {
        return vita_fs_path;
    }

    void set_patch_path(const fs::path &p) {
        patch_path = p;
    }
    fs::path get_patch_path() const {
        return patch_path;
    }

    void set_cheat_path(const fs::path &p) {
        cheat_path = p;
    }
    fs::path get_cheat_path() const {
        return cheat_path;
    }

    void set_log_path(const fs::path &p) {
        log_path = p;
    }
    fs::path get_log_path() const {
        return log_path;
    }

    void set_config_path(const fs::path &p) {
        config_path = p;
    }
    fs::path get_config_path() const {
        return config_path;
    }

    void set_shared_path(const fs::path &p) {
        shared_path = p;
    }
    fs::path get_shared_path() const {
        return shared_path;
    }

    void set_cache_path(const fs::path &p) {
        cache_path = p;
    }
    fs::path get_cache_path() const {
        return cache_path;
    }
    void set_static_assets_path(const fs::path &p) {
        static_assets_path = p;
    }
    fs::path get_static_assets_path() const {
        return static_assets_path;
    }
}; // class root

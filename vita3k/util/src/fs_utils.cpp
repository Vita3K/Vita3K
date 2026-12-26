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

#include <util/fs.h>
#include <util/string_utils.h>

#include <SDL3/SDL_iostream.h>

#include <chrono>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fs_utils {

fs::path construct_file_name(const fs::path &base_path, const fs::path &folder_path, const fs::path &file_name, const fs::path &extension) {
    // std's operator/ replaces on a rooted rhs and adds a separator for an empty one, unlike Boost
    fs::path full_file_path{ base_path };
    for (const auto &part : { folder_path.relative_path(), file_name.relative_path() }) {
        if (!part.empty())
            full_file_path /= part;
    }
    if (!extension.empty())
        full_file_path.replace_extension(extension);

    return generic_path(full_file_path);
}

fs::path generic_path(const fs::path &path) {
    return path.generic_string<fs::path::value_type>();
}

std::time_t to_time_t(const fs::file_time_type time) {
    // MSVC's file_clock only has to_utc, and libc++ lacks clock_cast
#ifdef _MSVC_STL_VERSION
    const auto sys_time = std::chrono::clock_cast<std::chrono::system_clock>(time);
#else
    const auto sys_time = fs::file_time_type::clock::to_sys(time);
#endif
    return std::chrono::system_clock::to_time_t(std::chrono::time_point_cast<std::chrono::system_clock::duration>(sys_time));
}

fs::file_time_type from_time_t(const std::time_t time) {
    const auto sys_time = std::chrono::system_clock::from_time_t(time);
#ifdef _MSVC_STL_VERSION
    const auto file_time = std::chrono::clock_cast<fs::file_time_type::clock>(sys_time);
#else
    const auto file_time = fs::file_time_type::clock::from_sys(sys_time);
#endif
    return std::chrono::time_point_cast<fs::file_time_type::duration>(file_time);
}

std::string path_to_utf8(const fs::path &path) {
    if constexpr (sizeof(fs::path::value_type) == sizeof(wchar_t)) {
        return string_utils::wide_to_utf(path.wstring());
    } else {
        return path.string();
    }
}

fs::path utf8_to_path(const std::string &str) {
    if constexpr (sizeof(fs::path::value_type) == sizeof(wchar_t)) {
        return fs::path{ string_utils::utf_to_wide(str) };
    } else {
        return fs::path{ str };
    }
}

fs::path path_concat(const fs::path &path1, const fs::path &path2) {
    return fs::path{ path1.native() + path2.native() };
}

bool dump_data(const fs::path &path, const void *data, const std::streamsize size) {
    std::ofstream of{ path, std::ofstream::binary };
    if (of.fail())
        return false;
    of.write(static_cast<const char *>(data), size);
    of.close();
    return !of.fail();
}
template <typename T>
static bool read_data(const fs::path &path, std::vector<T> &data) {
    data.clear();
    SDL_IOStream *file = SDL_IOFromFile(fs_utils::path_to_utf8(path).c_str(), "rb");
    if (!file) {
        return false;
    }

    // Get the size of the file
    const Sint64 size = SDL_GetIOSize(file);
    if (size <= 0) {
        SDL_CloseIO(file);
        return false;
    }

    // Resize the vector to fit the file content
    data.resize(size);

    // Read the content of the file
    if (SDL_ReadIO(file, data.data(), size) != size) {
        SDL_CloseIO(file);
        data.clear();
        return false;
    }

    SDL_CloseIO(file);
    return true;
}

bool read_data(const fs::path &path, std::vector<uint8_t> &data) { return read_data<uint8_t>(path, data); }
bool read_data(const fs::path &path, std::vector<int8_t> &data) { return read_data<int8_t>(path, data); }
bool read_data(const fs::path &path, std::vector<char> &data) { return read_data<char>(path, data); }

bool copy_directory_contents(const fs::path &src_path, const fs::path &dst_path, const fs::copy_options options) {
    try {
        if (!fs::is_directory(src_path))
            return false;

        fs::create_directories(dst_path);

        for (const auto &src : fs::recursive_directory_iterator(src_path)) {
            const auto relative_path = fs::relative(src.path(), src_path);
            const auto output_path = dst_path / relative_path;

            if (fs::is_directory(src)) {
                fs::create_directories(output_path);
            } else if (fs::is_regular_file(src)) {
                fs::create_directories(output_path.parent_path());
                fs::copy_file(src.path(), output_path, options);
            }
        }

        return true;
    } catch (const std::exception &) {
        return false;
    }
}

// Gives write access to the entries of one type in a tree, never following a link
static void add_write_access(const fs::path &path, const fs::file_type type) {
    std::error_code ignored;
    const fs::file_type path_type = fs::symlink_status(path, ignored).type();
    if (path_type == type)
        fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ignored);
    if (path_type != fs::file_type::directory)
        return;
    std::error_code walk_error;
    for (auto it = fs::recursive_directory_iterator(path, walk_error); !walk_error && it != fs::recursive_directory_iterator(); it.increment(walk_error)) {
        if (it->symlink_status(ignored).type() == type)
            fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add, ignored);
    }
}

std::uintmax_t remove_tree(const fs::path &path, std::error_code &error) {
    // A read only entry never stops its own removal, so the directories get write access first
    add_write_access(path, fs::file_type::directory);
    const std::uintmax_t removed = fs::remove_all(path, error);
    if (!error)
        return removed;
    // The files get it only when the host refuses to remove a read only file, and a failed pass counts nothing
    add_write_access(path, fs::file_type::regular);
    return fs::remove_all(path, error);
}

std::uintmax_t remove_tree(const fs::path &path) {
    std::error_code error;
    const std::uintmax_t removed = remove_tree(path, error);
    if (error)
        throw fs::filesystem_error("remove_tree", path, error);
    return removed;
}

LockFile::LockFile(const fs::path &path) {
#ifdef _WIN32
    // No sharing makes a second open fail while this one is held, and the file goes away with the handle
    handle = reinterpret_cast<std::intptr_t>(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
#else
    // The file is never removed, otherwise two processes could each lock another file of the same name
    handle = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if ((handle != -1) && (flock(static_cast<int>(handle), LOCK_EX | LOCK_NB) != 0)) {
        close(static_cast<int>(handle));
        handle = -1;
    }
#endif
}

LockFile::~LockFile() {
    if (handle == -1)
        return;
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
    close(static_cast<int>(handle));
#endif
}

} // namespace fs_utils

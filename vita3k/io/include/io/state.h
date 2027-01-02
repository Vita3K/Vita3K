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

#include <io/filesystem.h>
#include <io/types.h>
#include <io/util.h>

#include <array>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

// Class for all needed information to access files on Vita3K.
class FileStats : public VitaStats {
    // Host file pointer
    FilePtr wrapped_file;

public:
    std::mutex mutex;
    bool closed = false;
    // Set while the entry is read only, guarded by IOState::write_mutex once the file is listed
    bool read_only = false;

    // Constructor used for files
    // Based on https://codereview.stackexchange.com/questions/4679/
    explicit FileStats(const char *vita, const std::string &t, const fs::path &file, const int open, FilePtr stream)
        : wrapped_file(std::move(stream)) {
        file_info.vita_loc = vita;
        file_info.translated = t;
        file_info.sys_loc = file;
        file_info.open_mode = open;
        file_info.file_mode = SCE_SO_IFREG | SCE_SO_IROTH;
        file_info.access_mode = SCE_S_IFREG;
    }

    bool is_regular_file() const {
        return file_info.file_mode & SCE_SO_IFREG;
    }

    // Check if the file is writable
    bool can_write_file() const {
        if (!is_regular_file())
            return false;

        return can_write(file_info.open_mode);
    }

    // File operations
    FILE *get_file_pointer() const {
        return wrapped_file.get();
    }

    int close() {
        FILE *const stream = wrapped_file.release();
        return stream ? std::fclose(stream) : 0;
    }

    // File functions
    SceOff read(void *input_data, int element_size, SceSize element_count) const;
    SceOff write(const void *data, SceSize size, int count) const;
    int truncate(SceOff size) const;
    // Writes the buffered data out to the host disk
    int sync() const;
    bool seek(SceOff offset, SceIoSeekMode seek_mode) const;
    SceOff tell() const;
};

// Class for implementing Directory structure; path names are wide for Windows, normal for else
class DirStats : public VitaStats {
    // Shared directory pointer
    DirPtr dir_ptr;

public:
    std::mutex mutex;

    DirStats(const char *vita, const std::string &t, const fs::path &file, DirPtr ptr) {
        dir_ptr = std::move(ptr);

        file_info.vita_loc = vita;
        file_info.translated = t;
        file_info.sys_loc = file;
        file_info.open_mode = SCE_O_RDONLY;
        file_info.file_mode = SCE_SO_IFDIR | SCE_SO_IROTH;
        file_info.access_mode = SCE_S_IFDIR | SCE_S_IRUSR;
    }

    auto get_dir_ptr() const {
        return get_system_dir_ptr(dir_ptr);
    }

    bool is_directory() const {
        return file_info.file_mode & SCE_SO_IFDIR;
    }
};

using TtyFiles = std::map<SceUID, TtyType>;
using StdFiles = std::map<SceUID, std::shared_ptr<FileStats>>;
using DirEntries = std::map<SceUID, std::shared_ptr<DirStats>>;

struct IOState {
    struct DevicePaths {
        std::string app0;
        std::string savedata0;
        std::string addcont0;
        std::string cache0;
    } device_paths;

    std::string addcont;
    std::string content_id;
    std::string savedata;
    std::string title_id;
    std::string app_path;

    std::string user_id;
    std::string user_name;

    bool redirect_stdio;
    // Homebrew retains its existing device-root exception independently of the SELF access level.
    bool game_level = true;
    bool system_io = false;

    mutable std::mutex fd_mutex;
    // A descriptor is a UID, so 0 is never one
    SceUID next_fd = 1;
    TtyFiles tty_files;
    StdFiles std_files;
    // The stdin, stdout and stderr the process opens at its start
    std::array<SceUID, 3> stdio_fds{};
    DirEntries dir_entries;

    // Guards cachemap and scanned_case_roots, as guest threads look files up at the same time
    std::mutex cachemap_mutex;
    std::unordered_map<std::string, std::string> cachemap;
    // The directories already walked into cachemap, a miss below them doesn't walk them again until an entry is made there
    std::set<std::string> scanned_case_roots;
    bool case_isens_find_enabled = false;

    std::mutex overlay_mutex;
    // Taken by every write and truncate, so an APPEND write goes to the end the other descriptors left
    mutable std::mutex write_mutex;
    SceUID next_overlay_id = 1;
    // overlay in the order they should be applied
    std::vector<FiosOverlay> overlays;
};

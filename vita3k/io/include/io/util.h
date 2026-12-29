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

#undef st_atime
#undef st_ctime
#undef st_mtime

#include <io/types.h>
#include <util/fs.h>

using TtyType = uint8_t;

inline constexpr TtyType TTY_UNKNOWN = 0b00;
inline constexpr TtyType TTY_IN = 0b01;
inline constexpr TtyType TTY_OUT = 0b10;

struct FileInfo {
    std::string vita_loc; // The actual location on the Vita
    fs::path sys_loc; // The actual location in the Vita emulated fs.
    int open_mode; // One or more SceIoMode flags
    int file_mode; // One or more SceIoFileMode flags

    FileInfo()
        : open_mode(SCE_O_RDONLY)
        , file_mode(SCE_SO_IFREG | SCE_SO_IROTH) {}
};

inline bool can_write(const int mode) {
    return mode & SCE_O_WRONLY || mode & SCE_O_APPEND || mode & SCE_O_CREAT;
}

class VitaStats {
protected:
    FileInfo file_info;

public:
    const char *get_vita_loc() const {
        return file_info.vita_loc.c_str();
    }

    const fs::path &get_system_location() const {
        return file_info.sys_loc;
    }

    int get_open_mode() const {
        return file_info.open_mode;
    }
};

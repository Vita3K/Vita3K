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

constexpr int SCE_IO_DEVCTL_GET_FREE_SPACE = 0x3001;

constexpr int SCE_ERROR_ERRNO_ENOENT = 0x80010002; // Associated file or directory does not exist
constexpr int SCE_ERROR_ERRNO_EIO = 0x80010005; // Input/output error
constexpr int SCE_ERROR_ERRNO_EBADF = 0x80010009; // Bad file descriptor
constexpr int SCE_ERROR_ERRNO_ENOMEM = 0x8001000C; // Not enough memory
constexpr int SCE_ERROR_ERRNO_EACCES = 0x8001000D; // Permission denied
constexpr int SCE_ERROR_ERRNO_EFAULT = 0x8001000E; // Bad address
constexpr int SCE_ERROR_ERRNO_EBUSY = 0x80010010; // Device or resource busy
constexpr int SCE_ERROR_ERRNO_EEXIST = 0x80010011; // File exists
constexpr int SCE_ERROR_ERRNO_ENODEV = 0x80010013; // No such device
constexpr int SCE_ERROR_ERRNO_ENOTDIR = 0x80010014; // Not a directory
constexpr int SCE_ERROR_ERRNO_EISDIR = 0x80010015; // Is a directory
constexpr int SCE_ERROR_ERRNO_EINVAL = 0x80010016; // Invalid argument
constexpr int SCE_ERROR_ERRNO_EMFILE = 0x80010018; // Too many files are open
constexpr int SCE_ERROR_ERRNO_ENOSPC = 0x8001001C; // No space left on device
constexpr int SCE_ERROR_ERRNO_EUNSUP = 0x80010030; // Not supported
constexpr int SCE_ERROR_ERRNO_EBADFD = 0x80010051; // File descriptor is invalid for this operation

#define SCE_IO_IOCTL_SET_BUFFER_CACHE 0x1001
#define SCE_IO_IOCTL_GET_BUFFER_CACHE 0x1002
#define SCE_IO_IOCTL_CLEAR_INTERNAL 0x1802
constexpr int SCE_ERROR_ERRNO_ENOTEMPTY = 0x8001005A; // Directory not empty

// The kernel errors the io calls give for a guest buffer that isn't mapped and a name past its copy limit
constexpr int SCE_IO_ERROR_INVALID_MEMORY_ACCESS = 0x80022005;
constexpr int SCE_IO_ERROR_NO_MEMORY = 0x8002710B;
constexpr int SCE_ERROR_ERRNO_ENAMETOOLONG = 0x8001005B; // File name too long
constexpr int SCE_ERROR_ERRNO_EOPNOTSUPP = 0x8001005F; // Operation not supported

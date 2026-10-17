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

#include <io/filesystem.h>
#include <io/util.h>

#include <cerrno>
#include <cstdio>

#ifdef _WIN32
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#endif

#ifdef _WIN32
// To open wide files for Boost.Filesystem, we also need the appropriate wide mode flags for Windows, and normal flags for other OS
const wchar_t *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return L"rb+";
    return L"rb";
}

#else
const char *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return "rb+";
    return "rb";
}
#endif

FilePtr create_file_with_delete_sharing(const fs::path &path, const int open_mode) {
#ifdef _WIN32
    const DWORD access = (open_mode & SCE_O_WRONLY) ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    const HANDLE handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        switch (GetLastError()) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            errno = ENOENT;
            break;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            errno = EACCES;
            break;
        default:
            errno = EIO;
            break;
        }
        return FilePtr(nullptr, std::fclose);
    }
    const int descriptor_flags = _O_BINARY | ((open_mode & SCE_O_WRONLY) ? _O_RDWR : _O_RDONLY);
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), descriptor_flags);
    if (fd < 0) {
        CloseHandle(handle);
        return FilePtr(nullptr, std::fclose);
    }
    auto *file = _fdopen(fd, (open_mode & SCE_O_WRONLY) ? "rb+" : "rb");
    if (!file)
        _close(fd);
    return FilePtr(file, std::fclose);
#else
    return create_file(path, open_mode);
#endif
}

int create_new_file(const fs::path &path) {
#ifdef _WIN32
    FILE *const file = _wfopen(path.generic_wstring().c_str(), L"wbx");
#else
    FILE *const file = std::fopen(path.generic_string().c_str(), "wbx");
#endif
    if (!file)
        return errno;
    std::fclose(file);
    return 0;
}

std::error_code rename_no_replace(const fs::path &from, const fs::path &to) {
#ifdef _WIN32
    DWORD error;
    for (unsigned attempt = 0;; ++attempt) {
        if (MoveFileExW(from.generic_wstring().c_str(), to.generic_wstring().c_str(), 0))
            return {};
        error = GetLastError();
        if (error != ERROR_ACCESS_DENIED || attempt == 5)
            break;
        Sleep(25U << attempt);
    }
    return std::error_code(static_cast<int>(error), std::system_category());
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
        return {};
    return std::error_code(errno, std::generic_category());
#elif defined(__linux__)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
        return {};
    if (errno != ENOSYS && errno != EINVAL)
        return std::error_code(errno, std::generic_category());
    // A kernel or filesystem without the flag gets the check and the rename as two steps
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#else
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#endif
}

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

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <io.h>
#else
#define _FILE_OFFSET_BITS 64
#include <cstdio>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <io/state.h>
#include <limits>
#include <mem/functions.h>

static const uint32_t page_size = []() -> uint32_t {
#ifdef _WIN32
    SYSTEM_INFO system_info = {};
    GetSystemInfo(&system_info);
    return system_info.dwPageSize;
#else
    return static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
}();

static void touch_input_byte(volatile uint8_t *input_addr, size_t index) {
    notify_write_access(const_cast<uint8_t *>(input_addr + index));
    const uint8_t value = input_addr[index];
    input_addr[index] = value;
}

SceOff FileStats::read(void *input_data, const int element_size, const SceSize element_count) const {
    if (!wrapped_file)
        return -1;

    if (virtual_offset >= 0 || element_size == 0 || element_count == 0)
        return 0;

    // Notify protected-memory callbacks before preserving each byte, then touch each page for host I/O.
    volatile uint8_t *input_addr = reinterpret_cast<volatile uint8_t *>(input_data);
    const size_t size = static_cast<size_t>(element_size) * element_count;
    for (size_t i = 0; i < size; i += page_size)
        touch_input_byte(input_addr, i);
    touch_input_byte(input_addr, size - 1);

    return fread(input_data, element_size, element_count, wrapped_file.get());
}

SceOff FileStats::write(const void *data, const SceSize size, const int count) const {
    if (!can_write_file())
        return -1;

    if (virtual_offset >= 0 && size && count) {
        errno = EFBIG;
        return -1;
    }

    return fwrite(data, size, count, get_file_pointer());
}

int FileStats::truncate(const SceOff size) const {
#ifdef _WIN32
    return _chsize_s(_fileno(get_file_pointer()), size);
#else
    return ftruncate(fileno(get_file_pointer()), size);
#endif
}

int FileStats::sync() const {
    if (fflush(get_file_pointer()) != 0)
        return -1;
#ifdef _WIN32
    return _commit(_fileno(get_file_pointer()));
#else
    return fsync(fileno(get_file_pointer()));
#endif
}

bool FileStats::seek(const SceOff offset, const SceIoSeekMode seek_mode) const {
    if (!wrapped_file)
        return false;

    auto base = SEEK_SET;
    switch (seek_mode) {
    case SCE_SEEK_SET:
        base = SEEK_SET;
        break;
    case SCE_SEEK_CUR:
        base = SEEK_CUR;
        break;
    case SCE_SEEK_END:
        base = SEEK_END;
        break;
    default:
        return false;
    }

#ifdef _WIN32
    const int result = _fseeki64(wrapped_file.get(), offset, base);
#else
    const int result = fseeko(wrapped_file.get(), offset, base);
#endif
    if (result == 0) {
        virtual_offset = -1;
        return true;
    }
    // Some filesystems reject seeks past their maximum file size even without a write.
    if (base == SEEK_SET && offset > 0 && offset < std::numeric_limits<SceOff>::max() && is_regular_file() && (errno == EINVAL || errno == EOVERFLOW)) {
        virtual_offset = offset;
        return true;
    }
    return false;
}

SceOff FileStats::tell() const {
    if (!wrapped_file)
        return -1;
    if (virtual_offset >= 0)
        return virtual_offset;

#ifdef _WIN32
    return _ftelli64(wrapped_file.get());
#else
    return ftello(wrapped_file.get());
#endif
}

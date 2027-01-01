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

#include <io/state.h>
#include <mem/functions.h>

#include <limits>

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
    if (!wrapped_file && !image_file)
        return -1;

    if (element_size == 0 || element_count == 0)
        return 0;

    // Notify protected-memory callbacks before preserving each byte, then touch each page for host I/O.
    volatile uint8_t *input_addr = reinterpret_cast<volatile uint8_t *>(input_data);
    const size_t size = static_cast<size_t>(element_size) * element_count;
    for (size_t i = 0; i < size; i += page_size)
        touch_input_byte(input_addr, i);
    touch_input_byte(input_addr, size - 1);

    if (image_file) {
        const auto read = image_file->read(image_pos, input_data, static_cast<size_t>(element_size) * element_count);
        image_pos += read;
        return read / element_size;
    }

    return fread(input_data, element_size, element_count, wrapped_file.get());
}

SceOff FileStats::write(const void *data, const SceSize size, const int count) const {
    if (!can_write_file())
        return -1;

    // The host can't write from a protected page, and only an access of our own gives the page back. A surface is stored
    // to memory at its first read too.
    const volatile uint8_t *const bytes = static_cast<const volatile uint8_t *>(data);
    const size_t length = static_cast<size_t>(size) * count;
    for (size_t i = 0; i < length; i += page_size)
        static_cast<void>(bytes[i]);
    if (length > 0)
        static_cast<void>(bytes[length - 1]);

    return fwrite(data, size, count, get_file_pointer());
}

int FileStats::truncate(const SceOff size) const {
    if (!wrapped_file)
        return -1;

#ifdef _WIN32
    return _chsize_s(_fileno(get_file_pointer()), size);
#else
    return ftruncate(fileno(get_file_pointer()), size);
#endif
}

int FileStats::sync() const {
    if (!wrapped_file)
        return -1;

    if (fflush(get_file_pointer()) != 0)
        return -1;
#ifdef _WIN32
    return _commit(_fileno(get_file_pointer()));
#else
    return fsync(fileno(get_file_pointer()));
#endif
}

bool FileStats::seek(const SceOff offset, const SceIoSeekMode seek_mode) const {
    if (image_file) {
        SceOff base = 0;
        switch (seek_mode) {
        case SCE_SEEK_SET:
            break;
        case SCE_SEEK_CUR:
            base = image_pos;
            break;
        case SCE_SEEK_END:
            base = image_file->size();
            break;
        default:
            return false;
        }
        if ((offset < 0) ? (base + offset < 0) : (offset > std::numeric_limits<SceOff>::max() - base))
            return false;
        image_pos = base + offset;
        return true;
    }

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
    return _fseeki64(wrapped_file.get(), offset, base) == 0;
#else
    return fseeko(wrapped_file.get(), offset, base) == 0;
#endif
}

SceOff FileStats::tell() const {
    if (image_file)
        return image_pos;

    if (!wrapped_file)
        return -1;

#ifdef _WIN32
    return _ftelli64(wrapped_file.get());
#else
    return ftello(wrapped_file.get());
#endif
}

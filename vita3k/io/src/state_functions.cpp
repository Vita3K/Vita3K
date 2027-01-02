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
#include <pfsmgr/functions.h>
#include <util/log.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>

bool IOState::has_system_io_access() const {
    return access_level == IOAccessLevel::System || access_level == IOAccessLevel::Kernel;
}

bool IOState::can_modify_device_root() const {
    return has_system_io_access() || unrestricted_homebrew_root;
}

FileStats::FileStats(const char *vita, const fs::path &file, int open, std::shared_ptr<pfsmgr::File> pfs)
    : pfs_file(std::move(pfs))
    , pfs_offset(std::make_shared<SceOff>(0)) {
    file_info.vita_loc = vita;
    file_info.translated = vita;
    file_info.sys_loc = file;
    file_info.open_mode = open;
    file_info.file_mode = SCE_SO_IFREG | SCE_SO_IROTH;
    file_info.access_mode = SCE_S_IFREG;
}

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
    const auto lock = lock_operations();
    if (!is_open())
        return -1;

    if (element_size == 0 || element_count == 0)
        return 0;

    // Notify protected-memory callbacks before preserving each byte, then touch each page for host I/O.
    volatile uint8_t *input_addr = reinterpret_cast<volatile uint8_t *>(input_data);
    const size_t size = static_cast<size_t>(element_size) * element_count;
    for (size_t i = 0; i < size; i += page_size)
        touch_input_byte(input_addr, i);
    touch_input_byte(input_addr, size - 1);

    const auto bytes = read_unlocked(input_data, size);
    return bytes < 0 ? bytes : bytes / element_size;
}

SceOff FileStats::read_unlocked(void *input_data, size_t length) const {
    if (!pfs_file)
        return static_cast<SceOff>(fread(input_data, 1, length, wrapped_file.get()));
    try {
        if (savedata_access) {
            const auto session = savedata_access->load_session();
            if (session) {
                const auto data = session->read(savedata_relative);
                if (!data || savedata_access->needs_recovery.load())
                    throw std::runtime_error("savedata file is unavailable or requires recovery");
                const auto position = static_cast<uint64_t>(*pfs_offset);
                if (position >= data->size())
                    return 0;
                const auto count = std::min(length, data->size() - static_cast<size_t>(position));
                std::memcpy(input_data, data->data() + static_cast<size_t>(position), count);
                *pfs_offset += static_cast<SceOff>(count);
                return static_cast<SceOff>(count);
            }
        }
        const auto count = pfs_file->read(static_cast<uint64_t>(*pfs_offset), input_data, length);
        *pfs_offset += static_cast<SceOff>(count);
        return static_cast<SceOff>(count);
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot read PFS file '{}': {}", file_info.vita_loc, error.what());
        return -1;
    }
}

bool FileStats::has_read_error_unlocked() const {
    return wrapped_file && std::ferror(wrapped_file.get());
}

SceOff FileStats::write(const void *data, const SceSize size, const int count) const {
    const auto lock = lock_operations();
    if (!can_write_file() || !wrapped_file) {
        errno = EACCES;
        return -1;
    }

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

int FileStats::sync(const int flag) const {
    const auto lock = lock_operations();
    if (!is_open())
        return -1;

    // These backends have no flag-specific mode: sync host writes fully; PFS writes commit transactionally.
    static_cast<void>(flag);
    if (pfs_file || !can_write_file())
        return 0;

    FILE *const stream = wrapped_file.get();
    if (!stream || std::fflush(stream) != 0)
        return -1;
#ifdef _WIN32
    return _commit(_fileno(stream));
#else
    return fsync(fileno(stream));
#endif
}

int FileStats::truncate(const SceOff size) const {
    const auto lock = lock_operations();
    if (!wrapped_file) {
        errno = EACCES;
        return -1;
    }
#ifdef _WIN32
    return _chsize_s(_fileno(get_file_pointer()), size);
#else
    return ftruncate(fileno(get_file_pointer()), size);
#endif
}

bool FileStats::seek(const SceOff offset, const SceIoSeekMode seek_mode) const {
    const auto lock = lock_operations();
    if (!is_open())
        return false;

    if (pfs_file) {
        SceOff base = 0;
        if (seek_mode == SCE_SEEK_CUR)
            base = *pfs_offset;
        else if (seek_mode == SCE_SEEK_END) {
            try {
                const auto session = savedata_access ? savedata_access->load_session() : nullptr;
                if (session) {
                    const auto data = session->read(savedata_relative);
                    if (!data || savedata_access->needs_recovery.load())
                        throw std::runtime_error("savedata file is unavailable or requires recovery");
                    base = static_cast<SceOff>(data->size());
                } else {
                    base = static_cast<SceOff>(pfs_file->size());
                }
            } catch (const std::runtime_error &error) {
                LOG_ERROR("Cannot seek PFS file '{}': {}", file_info.vita_loc, error.what());
                return false;
            }
        } else if (seek_mode != SCE_SEEK_SET)
            return false;
        if ((offset < 0 && offset < -base) || (offset > 0 && base > std::numeric_limits<SceOff>::max() - offset))
            return false;
        *pfs_offset = base + offset;
        return true;
    }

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
    const auto lock = lock_operations();
    if (pfs_file)
        return *pfs_offset;
    if (!wrapped_file)
        return -1;

#ifdef _WIN32
    return _ftelli64(wrapped_file.get());
#else
    return ftello(wrapped_file.get());
#endif
}

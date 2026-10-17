// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mem/shared_memory.h>
#include <util/log.h>

#include <limits>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif
#endif

SharedMemoryView::SharedMemoryView(uint8_t *address, size_t size)
    : address(address)
    , mapped_size(size) {
}

SharedMemoryView::~SharedMemoryView() {
#ifdef _WIN32
    if (!UnmapViewOfFile(address))
        LOG_ERROR("Failed to unmap shared memory view: Windows error {}", GetLastError());
#else
    if (munmap(address, mapped_size) != 0)
        LOG_ERROR("Failed to unmap shared memory view: {}", std::strerror(errno));
#endif
}

#ifdef _WIN32
SharedMemory::SharedMemory(void *handle, size_t size)
    : handle(handle)
    , mapped_size(size) {
}
#else
SharedMemory::SharedMemory(int fd, size_t size)
    : fd(fd)
    , mapped_size(size) {
}
#endif

std::shared_ptr<SharedMemory> SharedMemory::create(size_t size) {
    if (!size) {
        LOG_ERROR("Cannot create a zero-sized shared memory region");
        return {};
    }
#ifdef _WIN32
    const uint64_t length = size;
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(length >> 32), static_cast<DWORD>(length), nullptr);
    if (!handle) {
        LOG_ERROR("Could not create shared memory of {} bytes: Windows error {}", size, GetLastError());
        return {};
    }
    return std::shared_ptr<SharedMemory>(new SharedMemory(handle, size));
#else
    if (size > static_cast<size_t>(std::numeric_limits<off_t>::max())) {
        LOG_ERROR("Shared memory size {} exceeds the host limit", size);
        return {};
    }
    int fd = -1;
#ifdef __linux__
#ifdef SYS_memfd_create
    fd = static_cast<int>(syscall(SYS_memfd_create, "vita3k-memblock", MFD_CLOEXEC));
#else
    errno = ENOSYS;
#endif
#else
    static std::atomic<uint64_t> next_id{ 0 };
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const auto name = "/vita3k-" + std::to_string(getpid()) + "-" + std::to_string(next_id.fetch_add(1));
        fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0) {
            if (shm_unlink(name.c_str()) != 0) {
                LOG_ERROR("Could not unlink shared memory name: {}", std::strerror(errno));
                close(fd);
                return {};
            }
            break;
        }
        if (errno != EEXIST)
            break;
    }
#endif
    if (fd < 0) {
        LOG_ERROR("Could not create shared memory of {} bytes: {}", size, std::strerror(errno));
        return {};
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        LOG_ERROR("Could not resize shared memory to {} bytes: {}", size, std::strerror(errno));
        close(fd);
        return {};
    }
    return std::shared_ptr<SharedMemory>(new SharedMemory(fd, size));
#endif
}

SharedMemory::~SharedMemory() {
#ifdef _WIN32
    if (!CloseHandle(handle))
        LOG_ERROR("Could not close shared memory: Windows error {}", GetLastError());
#else
    if (close(fd) != 0)
        LOG_ERROR("Could not close shared memory: {}", std::strerror(errno));
#endif
}

std::unique_ptr<SharedMemoryView> SharedMemory::map(bool writable, bool copy_on_write) const {
    if (copy_on_write && !writable) {
        LOG_ERROR("Cannot create a read-only copy-on-write view");
        return {};
    }
#ifdef _WIN32
    const DWORD access = copy_on_write ? FILE_MAP_COPY : (writable ? FILE_MAP_WRITE : FILE_MAP_READ);
    auto *address = static_cast<uint8_t *>(MapViewOfFile(handle, access, 0, 0, mapped_size));
    if (!address) {
        LOG_ERROR("Could not map shared memory: Windows error {}", GetLastError());
        return {};
    }
#else
    const int protection = PROT_READ | (writable ? PROT_WRITE : 0);
    int flags = copy_on_write ? MAP_PRIVATE : MAP_SHARED;
    int mapping_fd = fd;
#ifdef __APPLE__
    if (copy_on_write) {
        flags |= MAP_ANONYMOUS;
        mapping_fd = -1;
    }
#endif
    void *mapping = mmap(nullptr, mapped_size, protection, flags, mapping_fd, 0);
#ifdef __APPLE__
    if (mapping != MAP_FAILED && copy_on_write) {
        void *source = mmap(nullptr, mapped_size, PROT_READ, MAP_SHARED, fd, 0);
        if (source == MAP_FAILED) {
            const int error = errno;
            if (munmap(mapping, mapped_size) != 0)
                LOG_ERROR("Could not unmap failed copy-on-write view: {}", std::strerror(errno));
            LOG_ERROR("Could not map shared memory for copy-on-write view: {}", std::strerror(error));
            return {};
        }
        std::memcpy(mapping, source, mapped_size);
        if (munmap(source, mapped_size) != 0) {
            const int error = errno;
            if (munmap(mapping, mapped_size) != 0)
                LOG_ERROR("Could not unmap failed copy-on-write view: {}", std::strerror(errno));
            LOG_ERROR("Could not unmap shared memory source for copy-on-write view: {}", std::strerror(error));
            return {};
        }
    }
#endif
    if (mapping == MAP_FAILED) {
        LOG_ERROR("Could not map shared memory: {}", std::strerror(errno));
        return {};
    }
    auto *address = static_cast<uint8_t *>(mapping);
#endif
    return std::unique_ptr<SharedMemoryView>(new SharedMemoryView(address, mapped_size));
}

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

class SharedMemoryView {
public:
    ~SharedMemoryView();

    SharedMemoryView(const SharedMemoryView &) = delete;
    SharedMemoryView &operator=(const SharedMemoryView &) = delete;

    uint8_t *data() const { return address; }
    size_t size() const { return mapped_size; }

private:
    friend class SharedMemory;
    SharedMemoryView(uint8_t *address, size_t size);
    uint8_t *address;
    size_t mapped_size;
};

class SharedMemory {
public:
    static std::shared_ptr<SharedMemory> create(size_t size);
    ~SharedMemory();

    SharedMemory(const SharedMemory &) = delete;
    SharedMemory &operator=(const SharedMemory &) = delete;

    std::unique_ptr<SharedMemoryView> map(bool writable, bool copy_on_write = false) const;
    size_t size() const { return mapped_size; }

private:
#ifdef _WIN32
    SharedMemory(void *handle, size_t size);
    void *handle;
#else
    SharedMemory(int fd, size_t size);
    int fd;
#endif
    size_t mapped_size;
};

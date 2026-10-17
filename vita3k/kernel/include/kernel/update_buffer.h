// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <kernel/types.h>
#include <mem/block.h>

#include <array>
#include <memory>
#include <mutex>

struct MemState;

class UpdateBufferPool {
public:
    SceInt32 allocate(const char *export_name, MemState &mem, SceSize size, Address output);
    SceInt32 acquire(const char *export_name, MemState &mem, Address address, SceSize size);
    SceInt32 complete(const char *export_name, MemState &mem, Address address);
    SceInt32 release(const char *export_name, MemState &mem, Address address);
    void release_process(MemState &mem);

private:
    struct Entry {
        MemState *owner = nullptr;
        Block allocation;
        SceSize size = 0;
        bool allocated = false;
        bool in_use = false;
    };

    std::mutex mutex;
    std::array<Entry, 4> entries;
};

struct UpdateBufferProcess {
    std::mutex mutex;
    std::shared_ptr<UpdateBufferPool> pool;
    MemState *mem = nullptr;

    ~UpdateBufferProcess();
};

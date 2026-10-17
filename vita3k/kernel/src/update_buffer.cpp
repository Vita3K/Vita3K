// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <kernel/update_buffer.h>
#include <kernel/update_mgr.h>
#include <kernel/update_package.h>

#include <mem/functions.h>
#include <util/log.h>

#include <algorithm>
#include <limits>

SceInt32 UpdateBufferPool::allocate(const char *export_name, MemState &mem, SceSize size, Address output) {
    if (!size || !output) {
        LOG_WARN("SPKG buffer allocation rejected: size={} output={}", size, log_hex(output));
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    }

    const uint64_t aligned_size = (uint64_t(size) + STANDARD_PAGE_SIZE - 1) & ~uint64_t(STANDARD_PAGE_SIZE - 1);
    if (aligned_size > std::numeric_limits<SceSize>::max()) {
        LOG_WARN("SPKG buffer allocation size overflow: requested_size={}", size);
        return RET_ERROR(SCE_SBL_US_ERROR_NO_MEMORY);
    }

    const std::lock_guard lock(mutex);
    const auto entry = std::find_if(entries.begin(), entries.end(), [](const Entry &item) { return !item.allocation; });
    if (entry == entries.end()) {
        LOG_WARN("SPKG buffer allocation exhausted: requested_size={} slots={}", size, entries.size());
        return RET_ERROR(SCE_SBL_US_ERROR_NO_MEMORY);
    }

    const Address address = alloc(mem, static_cast<SceSize>(aligned_size), "SceSblUsUser");
    if (!address) {
        LOG_WARN("SPKG buffer allocation failed: requested_size={} allocated_size={}", size, aligned_size);
        return RET_ERROR(SCE_SBL_US_ERROR_NO_MEMORY);
    }
    Block allocation(address, [&mem](Address base) { free(mem, base); });
    if (!write_guest_memory(mem, output, &address, sizeof(address))) {
        LOG_WARN("SPKG buffer allocation output is invalid: output={} allocated_size={}", log_hex(output), aligned_size);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    entry->owner = &mem;
    entry->allocation = std::move(allocation);
    entry->size = size;
    entry->allocated = true;
    entry->in_use = false;
    LOG_INFO("SPKG buffer allocated: requested_size={} allocated_size={} address={}", size, aligned_size, log_hex(address));
    return SCE_KERNEL_OK;
}

SceInt32 UpdateBufferPool::acquire(const char *export_name, MemState &mem, Address address, SceSize size) {
    if (!address)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    if (!size)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const Entry &item) {
        return item.owner == &mem && item.allocation.get() == address;
    });
    if (entry == entries.end() || !entry->allocated)
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    if (entry->size != size)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    if (entry->in_use)
        return RET_ERROR(SCE_SBL_US_ERROR_BUSY);

    entry->in_use = true;
    return SCE_KERNEL_OK;
}

SceInt32 UpdateBufferPool::complete(const char *export_name, MemState &mem, Address address) {
    if (!address)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const Entry &item) {
        return item.owner == &mem && item.allocation.get() == address;
    });
    if (entry == entries.end())
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    if (!entry->in_use)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_STATE);

    entry->in_use = false;
    if (!entry->allocated) {
        entry->allocation = nullptr;
        entry->owner = nullptr;
        entry->size = 0;
    }
    return SCE_KERNEL_OK;
}

SceInt32 UpdateBufferPool::release(const char *export_name, MemState &mem, Address address) {
    if (!address) {
        LOG_WARN("SPKG buffer release rejected: null address");
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    }

    const std::lock_guard lock(mutex);
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const Entry &item) {
        return item.owner == &mem && item.allocation.get() == address && item.allocated;
    });
    if (entry == entries.end()) {
        LOG_WARN("SPKG buffer release rejected: unknown or unowned address={}", log_hex(address));
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    }

    entry->allocated = false;
    if (!entry->in_use) {
        entry->allocation = nullptr;
        entry->owner = nullptr;
        entry->size = 0;
    }
    LOG_INFO("SPKG buffer released: address={}", log_hex(address));
    return SCE_KERNEL_OK;
}

void UpdateBufferPool::release_process(MemState &mem) {
    const std::lock_guard lock(mutex);
    for (auto &entry : entries) {
        if (entry.owner == &mem) {
            entry.allocation = nullptr;
            entry.owner = nullptr;
            entry.size = 0;
            entry.allocated = false;
            entry.in_use = false;
        }
    }
}

UpdateBufferProcess::~UpdateBufferProcess() {
    if (pool && mem)
        pool->release_process(*mem);
}
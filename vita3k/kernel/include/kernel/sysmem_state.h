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

#include <kernel/memory.h>
#include <mem/block.h>
#include <mem/shared_memory.h>

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct EmuEnvState;
struct MemState;
struct SecondarySharedMemBlockLease;

struct SecondarySharedMemBlock {
    std::mutex mutex;
    std::string name;
    SceKernelMemBlockType type{};
    SceSize size = 0;
    MemBlockClientInfo client_info;
    std::shared_ptr<SharedMemory> backing;
    bool accepting_opens = true;
    size_t clients = 0;
};

SceInt32 allocate_secondary_process_memblock(EmuEnvState &emuenv, MemState &mem, const std::string &name,
    SceKernelMemBlockType type, SceSize size, Address &base);
SceInt32 free_secondary_process_memblock(EmuEnvState &emuenv, MemState &mem, SceUID uid, bool vm_only,
    bool use_existing_state = false);

struct SecondaryMemblockMapping {
    MemState *mem = nullptr;
    std::shared_ptr<MemBlockOpenLease> base_lease;
    std::shared_ptr<SecondarySharedMemBlockLease> shared_lease;
    std::shared_ptr<SharedMemoryView> view;
    bool mapped = false;
};

struct SecondaryMemblock {
    std::shared_ptr<MemBlockOpenLease> base_lease;
    std::shared_ptr<SecondarySharedMemBlock> shared_owner;
    std::shared_ptr<SecondarySharedMemBlockLease> shared_lease;
    Block allocation;
    SceKernelMemBlockInfo info{};
    std::string name;
    bool vm = false;
    std::optional<MemBlockClientInfo> client_info;
    uint8_t *shared_backing = nullptr;
    std::shared_ptr<SecondaryMemblockMapping> mapping;
    SceUInt32 opened_with_flags = 0;
};

struct SecondaryMemblockState {
    std::mutex mutex;
    std::map<SceUID, SecondaryMemblock> blocks;
    uint64_t allocated_user = 0;
    SceSize user_memory_limit = GAME_PART_SIZE;
    uint64_t allocated_cdram = 0;
    uint64_t allocated_phycont = 0;
    SceSize vm_space_used = 0;
};

struct SecondarySharedMemBlockLease {
    std::shared_ptr<SecondarySharedMemBlock> base;

    explicit SecondarySharedMemBlockLease(std::shared_ptr<SecondarySharedMemBlock> base)
        : base(std::move(base)) {
        ++this->base->clients;
    }

    SecondarySharedMemBlockLease(const SecondarySharedMemBlockLease &) = delete;
    SecondarySharedMemBlockLease &operator=(const SecondarySharedMemBlockLease &) = delete;

    ~SecondarySharedMemBlockLease() {
        const std::lock_guard lock(base->mutex);
        --base->clients;
    }

    static std::shared_ptr<SecondarySharedMemBlockLease> acquire(const std::shared_ptr<SecondarySharedMemBlock> &base) {
        const std::lock_guard lock(base->mutex);
        if (!base->accepting_opens)
            return {};
        return std::make_shared<SecondarySharedMemBlockLease>(base);
    }
};

struct MemBlockOpenLease {
    MemBlockRef base;
    std::shared_ptr<void> writable_alias;

    explicit MemBlockOpenLease(MemBlockRef base, std::shared_ptr<void> writable_alias = {})
        : base(std::move(base))
        , writable_alias(std::move(writable_alias)) {
        this->base->open_clients.fetch_add(1, std::memory_order_relaxed);
    }

    ~MemBlockOpenLease() {
        base->open_clients.fetch_sub(1, std::memory_order_relaxed);
    }
};

struct SysmemGuidEntry {
    Address object = 0;
    Address class_address = 0;
    Address name = 0;
    SceUInt32 visibility = 0;
    SceUInt32 attributes = 0;
    SceUInt32 reference_count = 0;
};

struct SysmemGuestAddressSpaceObject {
    Address object;
    Address class_address;
    SceInt32 ref_count;
    SceUInt32 lock;
    SceUInt32 type;
    SceUID process_id;
    Address context;
    std::array<Address, 32> partitions;
    std::array<SceUID, 32> partition_uids;
    std::array<Address, 16> physical_memory_parts;
    SceUID user_iopa;
    SceUID user_io_timer;
    Address user_io_timer_base;
    Address heap;
    SceUInt32 magic;
};

static_assert(sizeof(SysmemGuestAddressSpaceObject) == 0x170);
static_assert(offsetof(SysmemGuestAddressSpaceObject, process_id) == 0x14);

struct SysmemPhysicalPartEntry {
    std::array<SceUInt32, 4> create_args{};
};

struct SysmemGuidRegistryState {
    std::mutex mutex;
    std::unordered_map<SceUID, SysmemGuidEntry> entries;
    std::unordered_map<Address, SysmemPhysicalPartEntry> physical_parts;
    Address kernel_physical_part = 0;
    Address tool_physical_part = 0;
    Address game_physical_part = 0;
};

Address sysmem_get_or_create_kernel_address_space(MemState &mem, SysmemGuidRegistryState &state);

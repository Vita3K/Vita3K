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

#include <mem/allocator.h>
#include <mem/functions.h>
#include <mem/util.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

struct AllocMemPage {
    uint32_t allocated : 4;
    uint32_t size : 28;
};

static_assert(sizeof(AllocMemPage) == 4);

// The bits of a page's state
// What the guest may do with the page, a MemPerm. None for a page that no allocation holds or that
// isn't mapped to the guest.
constexpr uint8_t PAGE_PERM_MASK = 0x3;
// A protection holds the page back from the host, so an access to it faults
constexpr uint8_t PAGE_PROTECTED = 0x4;
// The page is in a memory block whose type doesn't let the app run code from it, so a fetch faults
constexpr uint8_t PAGE_NO_EXEC = 0x8;
// The page is in a block the app may only read, so a store of the app's code faults. The host keeps
// the host pages that hold only such pages read only, so the JIT's direct stores fault too.
constexpr uint8_t PAGE_NO_STORE = 0x10;
// The bits map_to_guest sets from its flags
constexpr uint8_t PAGE_MAP_FLAGS = PAGE_NO_EXEC | PAGE_NO_STORE;

using PageStates = std::unique_ptr<std::atomic<uint8_t>[]>;
using PagePtr = uint8_t *;
using Memory = std::unique_ptr<uint8_t[], std::function<void(uint8_t *)>>;
using AllocPageTable = std::unique_ptr<AllocMemPage[]>;
using PageTable = std::unique_ptr<PagePtr[]>;
using PageNameMap = std::map<int, std::string>;

struct ProtectBlockInfo {
    uint32_t size = 0;
    ProtectCallback callback;
    ProtectResolveCallback resolve;
};

struct ProtectSegmentInfo {
    std::multimap<Address, ProtectBlockInfo> blocks;
    uint32_t size = 0;
    MemPerm perm = MemPerm::None;

    explicit ProtectSegmentInfo() = default;
    explicit ProtectSegmentInfo(uint32_t size, MemPerm perm)
        : size(size)
        , perm(perm) {
    }
};

using ProtectSegmentTrees = std::map<Address, ProtectSegmentInfo, std::greater<>>;

struct MemExternalMapping {
    Address address;
    uint32_t size;
};

struct MemState {
    // Guards everything below but the memory itself. Only the functions of mem take it, and the fault
    // handler takes it too, so nothing that holds it touches guest memory that may fault.
    std::mutex mutex;

    uint32_t host_page_size = 0;
    Memory memory;
    AllocPageTable alloc_table;
    BitmapAllocator allocator;
    // The state of each page, its PAGE_ bits. Written with the mutex held, and read without it by
    // the checks of a guest address.
    PageStates pages;
    ProtectSegmentTrees protect_tree;

    PageNameMap page_name_map;

    bool use_page_table = false;
    PageTable page_table;
    // Larger host pages can contain both mapped and unmapped guest pages.
    // Only the JIT uses null entries to fall back to the CPU memory callbacks.
    PageTable jit_page_table;
    std::map<uintptr_t, MemExternalMapping, std::greater<>> external_mapping;

    std::atomic_flag invalid_access_logged;
};

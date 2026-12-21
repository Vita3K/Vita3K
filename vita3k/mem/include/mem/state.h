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

// Host memory the guest sees at more than one address, behind the host pages from its start key on
struct SharedPages {
    uint32_t size = 0;
    // The host's handle to it, for mapping it at another address
    int fd = -1;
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
    std::map<uintptr_t, MemExternalMapping, std::greater<>> external_mapping;

    // The host pages share_pages made shared, by their first address
    std::map<Address, SharedPages> shared_pages;
    // Whether share_pages ever ran, so a free may leave a shared host page behind
    bool pages_shared = false;

    std::atomic_flag invalid_access_logged;
};

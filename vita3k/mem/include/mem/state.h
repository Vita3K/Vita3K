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

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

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
    bool cache_invalidation = false;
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
    std::vector<uint8_t *> previous_page_table_entries;
    std::shared_ptr<void> lifetime;
    bool may_have_writable_aliases = false;
    bool prevent_overlays = false;
    bool copy_on_write = false;
    bool previous_memory_discarded = false;
};

struct WritableMemoryAliases {
    std::mutex mutex;
    std::map<std::pair<Address, uint32_t>, size_t> ranges;
    std::atomic<size_t> count{ 0 };
    std::atomic<uint64_t> generation{ 0 };
};

struct GuestMspace {
    Address base;
    uint32_t size;
    Address parent = 0;
    Address parent_allocation = 0;
    struct Allocation {
        Address backing;
        uint32_t size;
    };
    std::unordered_map<Address, Allocation> allocations;
};

struct ClibMspace {
    uint32_t capacity;
};

struct TrophyUnlockEvent {
    std::string npcomm_id;
    int32_t trophy_id = -1;
    int32_t grade = 0;
    bool hidden = false;
    std::string name;
};

enum class PromoterUtilTraceFunction : uint8_t {
    Init,
    Exit,
    PromotePkg,
    PromotePkgWithRif,
    GetState,
    GetResult,
    PromoteImport,
    Count,
};

inline constexpr size_t PROMOTER_UTIL_TRACE_FUNCTION_COUNT = static_cast<size_t>(PromoterUtilTraceFunction::Count);

struct MemState {
    // Guards allocations, guest page mappings and protections. The fault handler also takes it, so
    // code holding it must not touch guest memory that may fault.
    std::mutex mutex;
    std::mutex secondary_import_warning_mutex;
    std::unordered_map<uint32_t, uint64_t> secondary_import_warning_counts;

    uint64_t record_secondary_import_warning(uint32_t nid) {
        const std::lock_guard lock(secondary_import_warning_mutex);
        auto &count = secondary_import_warning_counts[nid];
        if (count != std::numeric_limits<uint64_t>::max())
            ++count;
        return count;
    }

    std::mutex generation_mutex;
    std::unordered_map<Address, GuestMspace> guest_mspaces;
    std::unordered_map<Address, GuestMemoryRange> retired_guest_mspaces;
    std::unordered_map<Address, ClibMspace> clib_mspaces;
    std::condition_variable pins_changed;
    uint64_t next_pin = 1;
    std::map<uint64_t, std::vector<GuestMemoryRange>> pinned_ranges;
    std::map<Address, uint32_t> retiring_external_ranges;
    // Shell users of protect_mutex share the lock used by the fault handler and page mappings.
    std::mutex &protect_mutex = mutex;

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
    std::atomic<uint32_t> writable_alias_mapping_count = 0;
    std::shared_ptr<WritableMemoryAliases> writable_aliases = std::make_shared<WritableMemoryAliases>();

    bool trace_silent_hill = false;
    bool trace_trophy_unlocks = false;
    bool trace_np_activity_post_status = false;
    Address trace_np_activity_post_status_pc = 0;
    bool trace_promoter_util = false;
    bool trace_promoter_shell = false;
    std::array<Address, PROMOTER_UTIL_TRACE_FUNCTION_COUNT> trace_promoter_util_entries{};
    std::function<void(const TrophyUnlockEvent &)> trophy_unlock_callback;
    std::function<void(std::string_view, std::optional<std::string_view>)> np_activity_post_status_callback;
    bool silent_hill_scheduler_experiment = false;
    bool silent_hill_late_wait_experiment = false;
    std::atomic<bool> trace_webview_graphics = false;
    std::atomic_flag invalid_access_logged;
};

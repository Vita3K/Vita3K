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

#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
const char *guest_memory_pool_name = "Guest Memory";
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

constexpr size_t TOTAL_MEM_SIZE = GiB(4);
#ifdef NDEBUG
constexpr bool PAGE_NAME_TRACKING = false;
#else
constexpr bool PAGE_NAME_TRACKING = true;
#endif

// The memory whose faults the handler takes, the one of the last init
static std::atomic<MemState *> fault_state = nullptr;
static void install_fault_handler();

static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name);
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm);
static void close_host_pages(MemState &state, Address address, uint32_t size);
static void protect_inner(MemState &state, Address addr, uint32_t size, MemPerm perm);
static void unprotect_inner(MemState &state, Address addr, uint32_t size);
static void delete_memory(uint8_t *memory);
#ifndef _WIN32
static void drop_shared_pages(MemState &state, Address address, uint64_t size);
#endif

#ifdef _WIN32
static std::string get_error_msg() {
    return std::system_category().message(GetLastError());
}
#else
static std::string get_error_msg() {
    return strerror(errno);
}
#endif

bool init(MemState &state, const bool use_page_table) {
#ifdef _WIN32
    SYSTEM_INFO system_info = {};
    GetSystemInfo(&system_info);
    state.host_page_size = system_info.dwPageSize;
#else
    state.host_page_size = static_cast<int>(sysconf(_SC_PAGESIZE));
#endif

    // A host page holds whole guest pages
    assert(state.host_page_size >= GUEST_PAGE_SIZE);

    state.invalid_access_logged.clear();

    void *preferred_address = reinterpret_cast<void *>(1ULL << 34);

#ifdef _WIN32
    state.memory = Memory(static_cast<uint8_t *>(VirtualAlloc(preferred_address, TOTAL_MEM_SIZE, MEM_RESERVE, PAGE_NOACCESS)), delete_memory);
    if (!state.memory) {
        // fallback
        state.memory = Memory(static_cast<uint8_t *>(VirtualAlloc(nullptr, TOTAL_MEM_SIZE, MEM_RESERVE, PAGE_NOACCESS)), delete_memory);

        if (!state.memory) {
            LOG_CRITICAL("VirtualAlloc failed: {}", get_error_msg());
            return false;
        }
    }
#else
    // http://man7.org/linux/man-pages/man2/mmap.2.html
    const int prot = PROT_NONE;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    const int fd = 0;
    const off_t offset = 0;
    // preferred_address is only a hint for mmap, if it can't use it, the kernel will choose itself the address
    state.memory = Memory(static_cast<uint8_t *>(mmap(preferred_address, TOTAL_MEM_SIZE, prot, flags, fd, offset)), delete_memory);
    if (state.memory.get() == MAP_FAILED) {
        LOG_CRITICAL("mmap failed {}", get_error_msg());
        return false;
    }
#endif

    const size_t table_length = TOTAL_MEM_SIZE / GUEST_PAGE_SIZE;
    state.alloc_table = AllocPageTable(new AllocMemPage[table_length]);
    memset(state.alloc_table.get(), 0, sizeof(AllocMemPage) * table_length);

    state.allocator.set_maximum(table_length);
    state.pages = std::make_unique<std::atomic<uint8_t>[]>(table_length);

    fault_state = &state;
    // Once per process, so the JIT's handler, which comes later and hands on what isn't its own, stays
    // in front of it for every app
    static std::once_flag fault_handler_installed;
    std::call_once(fault_handler_installed, install_fault_handler);

    // The null pages are an allocation that is never mapped to the guest, so every access to them
    // faults
    const Address null_address = alloc_inner(state, 0, state.host_page_size / GUEST_PAGE_SIZE, "null");
    assert(null_address == 0);

    state.use_page_table = use_page_table;
    if (use_page_table) {
        state.page_table = PageTable(new PagePtr[TOTAL_MEM_SIZE / GUEST_PAGE_SIZE]);
        // we use an absolute offset (it is faster), so each entry is the same
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / GUEST_PAGE_SIZE, state.memory.get());
    }

    return true;
}

static void delete_memory(uint8_t *memory) {
    if (memory != nullptr) {
#ifdef _WIN32
        const BOOL ret = VirtualFree(memory, 0, MEM_RELEASE);
        assert(ret);
#else
        munmap(memory, TOTAL_MEM_SIZE);
#endif
    }
}

// Whether the guest may do access with every page from start_page to end_page
static bool guest_may(const MemState &state, uint32_t start_page, uint32_t end_page, MemPerm access) {
    const auto needed = static_cast<uint8_t>(access);
    for (uint32_t page = start_page; page < end_page; page++) {
        if ((state.pages[page].load(std::memory_order_relaxed) & needed) != needed)
            return false;
    }
    return true;
}

// Sets what the guest may do with page_count pages from start_page on
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm) {
    for (uint32_t page = start_page; page < start_page + page_count; page++) {
        state.pages[page].store((state.pages[page].load() & ~PAGE_PERM_MASK) | static_cast<uint8_t>(perm));
    }
}

bool is_valid_addr(const MemState &state, Address addr) {
    const uint32_t page_num = addr / GUEST_PAGE_SIZE;
    return addr && guest_may(state, page_num, page_num + 1, MemPerm::ReadOnly);
}

// Whether the guest may do access with all of the len bytes at addr
static bool guest_may_len(const MemState &state, Address addr, uint32_t len, MemPerm access) {
    // An empty range reads nothing
    if (len == 0)
        return true;
    // The null pages are reserved, not guest memory
    if (addr < state.host_page_size)
        return false;
    const uint64_t end = static_cast<uint64_t>(addr) + len;
    if (end > (UINT64_C(1) << 32))
        return false;
    const uint32_t start_page = addr / GUEST_PAGE_SIZE;
    const uint32_t end_page = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    return guest_may(state, start_page, end_page, access);
}

bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len) {
    return guest_may_len(state, addr, len, MemPerm::ReadOnly);
}

bool is_writable_addr_len(const MemState &state, Address addr, uint32_t len) {
    return guest_may_len(state, addr, len, MemPerm::ReadWrite);
}

// The bytes from addr to the end of its page, at most left
static uint32_t page_chunk(Address addr, uint32_t left) {
    return std::min(left, GUEST_PAGE_SIZE - addr % GUEST_PAGE_SIZE);
}

uint32_t host_run_len(const MemState &state, Address addr, uint32_t size) {
    if (!state.use_page_table)
        return size;
    // Pages with the same table entry are one run of host memory
    const uint32_t first_page = addr / GUEST_PAGE_SIZE;
    uint32_t len = page_chunk(addr, size);
    for (uint32_t page = first_page + 1; len < size && page < TOTAL_MEM_SIZE / GUEST_PAGE_SIZE && state.page_table[page] == state.page_table[first_page]; page++)
        len += std::min(size - len, GUEST_PAGE_SIZE);
    return len;
}

bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size) {
    if (!is_valid_addr_len(state, src, size))
        return false;
    // Each page can have its own host memory
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        std::memcpy(static_cast<uint8_t *>(dst) + copied, Ptr<const uint8_t>(addr).get(state), count);
        copied += count;
    }
    return true;
}

bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size) {
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = dst + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        if (!is_writable_addr_len(state, addr, count))
            return false;
        std::memcpy(Ptr<uint8_t>(addr).get(state), static_cast<const uint8_t *>(src) + copied, count);
        copied += count;
    }
    return true;
}

int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max) {
    for (uint32_t copied = 0; copied < max;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, max - copied);
        if (!is_valid_addr_len(state, addr, count))
            return -1;
        // The terminator is looked for in the copy, so another thread writing the string meanwhile can't
        // leave the copy without one
        std::memcpy(dst + copied, Ptr<const char>(addr).get(state), count);
        if (const void *const end = std::memchr(dst + copied, '\0', count))
            return static_cast<int>(static_cast<const char *>(end) - dst);
        copied += count;
    }
    return static_cast<int>(max);
}

// Takes page_count pages from start_page on, which must be free, filled with zeros and not mapped
// to the guest
static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name) {
    // No pages, from a size of 0 or one that wrapped when rounded up to pages, would reserve nothing
    if (page_count == 0)
        return 0;
    if (state.allocator.allocate_at(start_page, page_count) < 0)
        return 0;
    const uint32_t page_num = start_page;

    const uint32_t size = page_count * GUEST_PAGE_SIZE;
    const Address addr = page_num * GUEST_PAGE_SIZE;

    const Address commit_start = align_down(addr, state.host_page_size);
    const Address commit_end = align(addr + size, state.host_page_size);
    const uint32_t commit_size = commit_end - commit_start;
    uint8_t *const commit_ptr = &state.memory[commit_start];

    // Make memory chunk available to access
#ifdef _WIN32
    const void *const ret = VirtualAlloc(commit_ptr, commit_size, MEM_COMMIT, PAGE_READWRITE);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
#else
    const int ret = mprotect(commit_ptr, commit_size, PROT_READ | PROT_WRITE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
#endif
    std::memset(&state.memory[addr], 0, size);
    // Until they are mapped to the guest the CPU faults on them
    close_host_pages(state, addr, size);

    AllocMemPage &page = state.alloc_table[page_num];
    assert(!page.allocated);
    page.allocated = 1;
    page.size = page_count;

    if (PAGE_NAME_TRACKING) {
        state.page_name_map.emplace(page_num, name);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyAllocN(reinterpret_cast<void *>(static_cast<uintptr_t>(addr)), size, guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    return addr;
}

static void align_to_page(Address &addr, uint32_t &size) {
    const Address end = align(addr + size, GUEST_PAGE_SIZE);
    addr = align_down(addr, GUEST_PAGE_SIZE);
    size = end - addr;
}

// Notes whether a protection holds the host pages of the size bytes at addr
static void note_protected_pages(MemState &state, Address addr, uint32_t size, bool is_protected) {
    if (size == 0)
        return;
    const uint32_t first = align_down(addr, state.host_page_size) / GUEST_PAGE_SIZE;
    const auto end = static_cast<uint32_t>((static_cast<uint64_t>(align_down(addr + size - 1, state.host_page_size)) + state.host_page_size) / GUEST_PAGE_SIZE);
    for (uint32_t page = first; page < end; page++) {
        const uint8_t bits = state.pages[page].load();
        state.pages[page].store(is_protected ? (bits | PAGE_PROTECTED) : (bits & ~PAGE_PROTECTED));
    }
}

// Sets the access the host has to the host pages at start
static bool set_host_access(uint8_t *start, size_t size, MemPerm perm) {
#ifdef _WIN32
    DWORD old_protect = 0;
    const BOOL ret = VirtualProtect(start, size, (perm == MemPerm::None) ? PAGE_NOACCESS : ((perm == MemPerm::ReadOnly) ? PAGE_READONLY : PAGE_READWRITE), &old_protect);
    LOG_CRITICAL_IF(!ret, "VirtualProtect failed: {}", get_error_msg());
    return ret;
#else
    const int ret = mprotect(start, size, (perm == MemPerm::None) ? PROT_NONE : ((perm == MemPerm::ReadOnly) ? PROT_READ : (PROT_READ | PROT_WRITE)));
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    return ret != -1;
#endif
}

// Whether the host page at the guest address holds no page mapped to the guest, only free ones and
// ones unmapped from it
static bool is_closed_host_page(const MemState &state, uint64_t address) {
    // Not all in the guest's address space
    if (address > (UINT64_C(1) << 32) - state.host_page_size)
        return false;
    const auto first = static_cast<uint32_t>(address / GUEST_PAGE_SIZE);
    for (uint32_t page = first; page < first + state.host_page_size / GUEST_PAGE_SIZE; page++) {
        if (state.pages[page].load() & PAGE_PERM_MASK)
            return false;
    }
    return true;
}

// The base of the host memory behind the guest address, which an external mapping places anywhere
static uint8_t *host_base(const MemState &state, Address addr) {
    return state.use_page_table ? state.page_table[addr / GUEST_PAGE_SIZE] : state.memory.get();
}

// Sets the access the host has to the host pages that hold the size bytes at addr of the memory at
// base. A host page with no page mapped to the guest is left alone, so it stays with no access all along.
static bool set_host_access(MemState &state, uint8_t *base, Address addr, uint32_t size, MemPerm perm) {
    uint8_t *const target = &base[addr];
    const auto begin = reinterpret_cast<uint8_t *>(align_down(reinterpret_cast<uintptr_t>(target), state.host_page_size));
    const auto end = reinterpret_cast<uint8_t *>(align(reinterpret_cast<uintptr_t>(target + size), state.host_page_size));
    const size_t host_page = state.host_page_size;
    bool ok = true;
    // One call for each run of host pages between the ones left alone
    for (uint8_t *page = begin; page < end; page += host_page) {
        if (is_closed_host_page(state, page - base))
            continue;
        uint8_t *const run_start = page;
        while (page + host_page < end && !is_closed_host_page(state, page + host_page - base))
            page += host_page;
        ok &= set_host_access(run_start, page + host_page - run_start, perm);
    }
    return ok;
}

static void unprotect_inner(MemState &state, Address addr, uint32_t size) {
    if (set_host_access(state, host_base(state, addr), addr, size, MemPerm::ReadWrite))
        note_protected_pages(state, addr, size, false);
}

static void protect_inner(MemState &state, Address addr, uint32_t size, const MemPerm perm) {
    note_protected_pages(state, addr, size, true);
    set_host_access(state, host_base(state, addr), addr, size, perm);
}

// Ends the protection at it the way an access to vaddr that faults does. Returns it for run_resolves.
static ProtectSegmentTrees::node_type end_protection(MemState &state, ProtectSegmentTrees::iterator it, Address vaddr, bool write) {
    for (auto &[block_addr, block] : it->second.blocks)
        block.callback(vaddr, write);

    unprotect_inner(state, it->first, it->second.size);
    return state.protect_tree.extract(it);
}

// Runs the resolve callbacks of a protection that ended. Call it with no lock held.
static void run_resolves(const ProtectSegmentTrees::node_type &ended, Address vaddr, bool write) {
    for (const auto &[block_addr, block] : ended.mapped().blocks) {
        if (block.resolve)
            block.resolve(vaddr, write);
    }
}

// Takes the fault of an access to the host address addr. Returns whether the access can go again.
static bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept {
    const uintptr_t memory_addr = reinterpret_cast<uintptr_t>(state.memory.get());
    const uintptr_t fault_addr = reinterpret_cast<uintptr_t>(addr);

    Address vaddr = 0;
    std::unique_lock<std::mutex> lock(state.mutex);
    if (fault_addr < memory_addr || fault_addr >= memory_addr + TOTAL_MEM_SIZE) {
        if (state.use_page_table) {
            // this may come from an external mapping
            uintptr_t addr_val = std::bit_cast<uintptr_t>(addr);
            auto it = state.external_mapping.lower_bound(addr_val);
            if (it != state.external_mapping.end() && addr_val < it->first + it->second.size) {
                vaddr = static_cast<Address>(addr_val - it->first + it->second.address);
            } else {
                return false;
            }
        } else {
            return false;
        }
    } else {
        vaddr = static_cast<Address>(fault_addr - memory_addr);
    }

    // The guest has no memory there, so the fault is its own
    if (!is_valid_addr(state, vaddr))
        return false;

    // Another thread's fault gave the page back already
    if (!(state.pages[vaddr / GUEST_PAGE_SIZE].load() & PAGE_PROTECTED))
        return true;

    const auto it = state.protect_tree.lower_bound(vaddr);
    if (it == state.protect_tree.end() || vaddr >= it->first + it->second.size) {
        // Protected with no segment, like the memory behind an external mapping
        unprotect_inner(state, align_down(vaddr, state.host_page_size), state.host_page_size);
        LOG_CRITICAL("Unhandled write protected region was valid. Address=0x{:X}", vaddr);
        return true;
    }

    const ProtectSegmentTrees::node_type ended = end_protection(state, it, vaddr, write);

    // The memory is accessible now, so what the resolve callbacks wait for can write to it
    lock.unlock();
    run_resolves(ended, vaddr, write);

    return true;
}

void notify_write_access(uint8_t *address) noexcept {
    if (MemState *const state = fault_state)
        static_cast<void>(handle_access_violation(*state, address, true));
}

// The first protection an access to the size guest bytes at addr faults on, or the tree's end when it
// faults on none. A load faults only on a protection with no access.
static ProtectSegmentTrees::iterator find_protection(MemState &state, Address addr, uint32_t size, bool write) {
    if (size == 0)
        return state.protect_tree.end();

    // A protection holds whole host pages. The tree goes from the highest protection down.
    const Address begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));
    auto it = state.protect_tree.lower_bound(static_cast<Address>(end - 1));
    while (it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > begin) {
        if (write || it->second.perm == MemPerm::None)
            return it;
        ++it;
    }
    return state.protect_tree.end();
}

bool read_guest(MemState &state, void *dst, Address src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            if (!guest_may_len(state, src, size, MemPerm::ReadOnly))
                return false;
            const auto it = find_protection(state, src, size, false);
            if (it == state.protect_tree.end())
                return copy_from_guest(state, dst, src, size);
            ended = end_protection(state, it, std::max(it->first, src), false);
        }
        run_resolves(ended, std::max(ended.key(), src), false);
    }
}

bool write_guest(MemState &state, Address dst, const void *src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            // A host tool also writes what the guest may only read, like a debugger does
            if (!guest_may_len(state, dst, size, MemPerm::ReadOnly))
                return false;
            const auto it = find_protection(state, dst, size, true);
            if (it == state.protect_tree.end()) {
                // Each page can have its own host memory
                for (uint32_t copied = 0; copied < size;) {
                    const uint32_t count = page_chunk(dst + copied, size - copied);
                    std::memcpy(Ptr<uint8_t>(dst + copied).get(state), static_cast<const uint8_t *>(src) + copied, count);
                    copied += count;
                }
                return true;
            }
            ended = end_protection(state, it, std::max(it->first, dst), true);
        }
        run_resolves(ended, std::max(ended.key(), dst), true);
    }
}

// The access left when protections with a and b hold the same pages
static MemPerm most_restrictive_perm(MemPerm a, MemPerm b) {
    if (a == MemPerm::None || b == MemPerm::None)
        return MemPerm::None;
    if (a == MemPerm::ReadOnly || b == MemPerm::ReadOnly)
        return MemPerm::ReadOnly;
    if (a == MemPerm::WriteOnly || b == MemPerm::WriteOnly)
        return MemPerm::WriteOnly;
    return MemPerm::ReadWrite;
}

bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve) {
    // An empty range protects nothing
    if (size == 0)
        return true;
    const std::lock_guard<std::mutex> lock(state.mutex);
    ProtectSegmentInfo protect(size, perm);
    align_to_page(addr, protect.size);

    ProtectBlockInfo block;
    // All the pages it holds, which tell remove_protect the parts it reaches into
    block.size = protect.size;
    block.callback = callback;
    block.resolve = resolve;

    protect.blocks.emplace(addr, std::move(block));

    // Every protection it overlaps merges into it. The tree goes from the highest protection down.
    Address start = addr;
    Address last = addr + protect.size - 1;
    auto it = state.protect_tree.lower_bound(last);
    while (it != state.protect_tree.end() && it->first + (it->second.size - 1) >= addr) {
        start = std::min(start, it->first);
        last = std::max(last, it->first + (it->second.size - 1));
        protect.blocks.merge(it->second.blocks); // transfer blocks to the new protect
        protect.perm = most_restrictive_perm(protect.perm, it->second.perm);
        it = state.protect_tree.erase(it);
    }
    protect.size = last - start + 1;

    protect_inner(state, start, protect.size, protect.perm);
    state.protect_tree.emplace(start, std::move(protect));
    return true;
}

// remove_protect with the lock held
static void remove_protect_inner(MemState &state, Address addr, uint32_t size) {
    if (size == 0)
        return;
    // A protection holds whole host pages, so the range goes out to them
    const Address begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));

    // The tree goes from the highest protection down
    auto it = state.protect_tree.lower_bound(static_cast<Address>(end - 1));
    while (it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > begin) {
        const Address protect_start = it->first;
        const uint64_t protect_end = static_cast<uint64_t>(protect_start) + it->second.size;
        const ProtectSegmentInfo protect = std::move(it->second);
        it = state.protect_tree.erase(it);

        // Only its part in the range opens, so the parts that stay are protected all along
        const Address open_start = std::max(protect_start, begin);
        unprotect_inner(state, open_start, static_cast<uint32_t>(std::min(protect_end, end) - open_start));
        // The parts of it outside the range stay, each with the blocks that reach into it
        const auto keep = [&](uint64_t part_start, uint64_t part_end) {
            if (part_start >= part_end)
                return;
            ProtectSegmentInfo part(static_cast<uint32_t>(part_end - part_start), protect.perm);
            for (const auto &[block_addr, block] : protect.blocks) {
                // Only what it holds of this part, so one that reaches into both parts isn't whole in each
                const uint64_t block_start = std::max<uint64_t>(block_addr, part_start);
                const uint64_t block_end = std::min(static_cast<uint64_t>(block_addr) + block.size, part_end);
                if (block_start >= block_end)
                    continue;
                ProtectBlockInfo kept = block;
                kept.size = static_cast<uint32_t>(block_end - block_start);
                part.blocks.emplace(static_cast<Address>(block_start), std::move(kept));
            }
            state.protect_tree.emplace(static_cast<Address>(part_start), std::move(part));
        };
        keep(protect_start, begin);
        keep(end, protect_end);
    }
}

void remove_protect(MemState &state, Address addr, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    remove_protect_inner(state, addr, size);
}

bool is_protecting(MemState &state, Address addr) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    return it != state.protect_tree.end() && addr < it->first + it->second.size;
}

void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr) {
    assert(size % GUEST_PAGE_SIZE == 0);
    if (!mem.use_page_table)
        return;

    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    uint8_t *page_table_entry = addr_ptr - addr;
    uint8_t *original_address = &mem.memory[addr];
    for (int block = 0; block < size / GUEST_PAGE_SIZE; block++) {
        // this is not thread write safe, but hopefully not other thread is busy copying while this happens
        memcpy(addr_ptr + block * GUEST_PAGE_SIZE, original_address + block * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE);
        mem.page_table[addr / GUEST_PAGE_SIZE + block] = page_table_entry;
    }

    const std::lock_guard<std::mutex> lock(mem.mutex);
    // Close the original memory, only its host pages that are all in the mapping, so the memory next
    // to it stays open on a host with pages over 4 KiB
    const uint64_t closed_start = align(static_cast<uint64_t>(addr), static_cast<uint64_t>(mem.host_page_size));
    const uint64_t closed_end = align_down(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(mem.host_page_size));
    if (closed_start < closed_end) {
        note_protected_pages(mem, static_cast<Address>(closed_start), static_cast<uint32_t>(closed_end - closed_start), true);
        set_host_access(mem, mem.memory.get(), static_cast<Address>(closed_start), static_cast<uint32_t>(closed_end - closed_start), MemPerm::None);
    }

    mem.external_mapping[addr_value] = { addr, size };
}

void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size) {
    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    MemExternalMapping mapping;
    const std::lock_guard<std::mutex> lock(mem.mutex);
    if (mem.use_page_table) {
        auto it = mem.external_mapping.find(addr_value);
        assert(it != mem.external_mapping.end());

        mapping = it->second;
        mem.external_mapping.erase(it);
    } else {
        mapping.address = static_cast<Address>(addr_ptr - mem.memory.get());
        mapping.size = size;
    }

    // End the protections on this range. Their parts outside it stay.
    remove_protect_inner(mem, mapping.address, mapping.size);

    if (mem.use_page_table) {
        // Open the original memory, which the pages don't point at yet
        if (set_host_access(mem, mem.memory.get(), mapping.address, mapping.size, MemPerm::ReadWrite))
            note_protected_pages(mem, mapping.address, mapping.size, false);
        // Copy back and reset the page table. Both memories are open now, so the copy takes no fault,
        // and with the lock held read_guest and write_guest don't see the pages half moved.
        for (int block = 0; block < mapping.size / GUEST_PAGE_SIZE; block++) {
            // this is not thread write safe, but hopefully not other thread is busy copying while this happens
            memcpy(&mem.memory[mapping.address] + block * GUEST_PAGE_SIZE, addr_ptr + block * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE);
            mem.page_table[mapping.address / GUEST_PAGE_SIZE + block] = mem.memory.get();
        }
    }
}

// Allocates size bytes of the user address space at a multiple of alignment, where 0 is any page,
// and maps them to the guest
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment) {
    const Address addr = allocate(state, user_main_memory_start, 0 - user_main_memory_start, size, alignment, name);
    if (addr)
        map_to_guest(state, addr, size, MemPerm::ReadWrite);
    return addr;
}

Address allocate_at(MemState &state, Address address, uint32_t size, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return allocate_at_locked(state, address, size, name);
}

Address allocate_at_locked(MemState &state, Address address, uint32_t size, std::string_view name) {
    const uint32_t wanted_page = address / GUEST_PAGE_SIZE;
    // Not past the end of the address space
    const uint64_t end = static_cast<uint64_t>(address) + size;
    if (end > (UINT64_C(1) << 32))
        return 0;
    const auto page_count = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE - wanted_page);
    const Address addr = alloc_inner(state, wanted_page, page_count, name);
    return addr ? address : 0;
}

std::pair<Address, uint32_t> free_range_locked(const MemState &state, Address base, Address end) {
    const uint32_t end_page = end / GUEST_PAGE_SIZE + (end % GUEST_PAGE_SIZE != 0);
    const auto [first, last] = state.allocator.free_run(base / GUEST_PAGE_SIZE, end_page);
    return { first * GUEST_PAGE_SIZE, (last - first) * GUEST_PAGE_SIZE };
}

// The lowest address in the range_size bytes from base of size free bytes that is a multiple of
// alignment, a power of two, and of a page, or 0
static Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment) {
    const auto page_count = static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE);
    // Only whole pages inside the range count, and the alignment is at least one page
    const uint64_t first_page = align(static_cast<uint64_t>(base), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE;
    const uint64_t end_page = (static_cast<uint64_t>(base) + range_size) / GUEST_PAGE_SIZE;
    if (page_count == 0 || end_page <= first_page)
        return 0;
    const auto page_align = static_cast<uint32_t>(std::max<uint64_t>(align(static_cast<uint64_t>(alignment), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE, 1));
    const int page_num = state.allocator.find_aligned(static_cast<uint32_t>(first_page), static_cast<uint32_t>(end_page), page_count, page_align);
    return page_num < 0 ? 0 : static_cast<Address>(page_num) * GUEST_PAGE_SIZE;
}

Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const Address addr = find_free(state, base, range_size, size, alignment);
    if (!addr)
        return 0;
    return alloc_inner(state, addr / GUEST_PAGE_SIZE, static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE), name);
}

// Gives the host memory of size bytes at address back, so an access to it faults
static void decommit(MemState &state, Address address, uint32_t size) {
    uint8_t *memory = &state.memory[address];
#ifdef _WIN32
    const BOOL ret = VirtualFree(memory, size, MEM_DECOMMIT);
    LOG_CRITICAL_IF(!ret, "VirtualFree failed: {}", get_error_msg());
#else
    if (state.pages_shared) {
        // The pages may be shared ones another address still shows, so they get new memory of their
        // own instead of the shared memory dropped, and a shared object no address shows goes
        const void *const ret = mmap(memory, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        LOG_CRITICAL_IF(ret == MAP_FAILED, "mmap failed: {}", get_error_msg());
        return;
    }
    int ret = mprotect(memory, size, PROT_NONE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    ret = madvise(memory, size, MADV_DONTNEED);
    LOG_CRITICAL_IF(ret == -1, "madvise failed: {}", get_error_msg());
#endif
}

// Takes the host access away from the host pages that hold any of the size bytes at address and
// no page mapped to the guest, so the CPU faults on them too. One that also holds a mapped page
// keeps its access.
static void close_host_pages(MemState &state, Address address, uint32_t size) {
    const uint64_t host_page = state.host_page_size;
    const uint64_t end = align(static_cast<uint64_t>(address) + size, host_page);
    for (uint64_t page = align_down(static_cast<uint64_t>(address), host_page); page < end; page += host_page) {
        if (!is_closed_host_page(state, page))
            continue;
        const uint64_t run_start = page;
        while (page + host_page < end && is_closed_host_page(state, page + host_page))
            page += host_page;
        set_host_access(&state.memory[run_start], page + host_page - run_start, MemPerm::None);
    }
}

// The pages that hold any of the size bytes at address, as the first one and their count
static std::pair<uint32_t, uint32_t> pages_of(Address address, uint32_t size) {
    const uint32_t first = address / GUEST_PAGE_SIZE;
    const auto end = static_cast<uint32_t>((static_cast<uint64_t>(address) + size + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    return { first, end - first };
}

// Gives the host pages that hold the size bytes at address their access back. The ones a protection
// covers get the protection's access and the rest open, which keeps the ones with only unmapped pages
// closed. With the state's mutex held.
static void open_host_pages(MemState &state, Address address, uint32_t size) {
    // The tree runs from the highest address down, and its segments don't overlap
    const uint64_t host_page = state.host_page_size;
    const uint64_t begin = align_down(static_cast<uint64_t>(address), host_page);
    uint64_t open_end = align(static_cast<uint64_t>(address) + size, host_page);
    for (auto it = state.protect_tree.lower_bound(static_cast<Address>(open_end - 1)); it != state.protect_tree.end() && it->first + static_cast<uint64_t>(it->second.size) > begin; ++it) {
        const uint64_t protect_end = align(it->first + static_cast<uint64_t>(it->second.size), host_page);
        if (protect_end < open_end)
            unprotect_inner(state, static_cast<Address>(protect_end), static_cast<uint32_t>(open_end - protect_end));
        // Only on the host pages of this range, since the rest of the segment kept its access
        const uint64_t replay_begin = std::max(static_cast<uint64_t>(it->first), begin);
        const uint64_t replay_end = std::min(protect_end, open_end);
        if (replay_begin < replay_end)
            protect_inner(state, static_cast<Address>(replay_begin), static_cast<uint32_t>(replay_end - replay_begin), it->second.perm);
        open_end = std::min(open_end, align_down(static_cast<uint64_t>(it->first), host_page));
    }
    if (begin < open_end)
        unprotect_inner(state, static_cast<Address>(begin), static_cast<uint32_t>(open_end - begin));
}

void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    // The host keeps a page the guest may only read writable, for the HLE code that fills it
    set_guest_perm(state, first, count, perm);
    open_host_pages(state, address, size);
}

void unmap_from_guest(MemState &state, Address address, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    set_guest_perm(state, first, count, MemPerm::None);
    close_host_pages(state, address, size);
}

void deallocate(MemState &state, Address address) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const uint32_t page_num = address / GUEST_PAGE_SIZE;
    assert(page_num >= 0);

    AllocMemPage &page = state.alloc_table[page_num];
    if (!page.allocated) {
        LOG_CRITICAL("Freeing unallocated page");
    }
    page.allocated = 0;

    state.allocator.free(page_num, page.size);
    for (uint32_t freed = page_num; freed < page_num + page.size; freed++)
        state.pages[freed].store(0);
    if (PAGE_NAME_TRACKING) {
        state.page_name_map.erase(page_num);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyFreeN(reinterpret_cast<void *>(static_cast<uintptr_t>(page_num) * GUEST_PAGE_SIZE), guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    assert(!state.use_page_table || state.page_table[address / GUEST_PAGE_SIZE] == state.memory.get());
    const Address region_start = page_num * GUEST_PAGE_SIZE;
    const Address region_end = region_start + page.size * GUEST_PAGE_SIZE;
#ifndef _WIN32
    // Opened again later, the pages get new shared memory
    drop_shared_pages(state, region_start, region_end - region_start);
#endif
    // A host page left with no mapped page takes no access from now on
    close_host_pages(state, region_start, region_end - region_start);

    Address host_page = align_down(region_start, state.host_page_size);
    Address batch_start = 0;
    uint32_t batch_size = 0;

    while (host_page < region_end) {
        Address host_page_end = host_page + state.host_page_size;
        uint32_t first_guest = host_page / GUEST_PAGE_SIZE;
        uint32_t last_guest = host_page_end / GUEST_PAGE_SIZE;

        if (state.allocator.free_slot_count(first_guest, last_guest) == (last_guest - first_guest)) {
            if (batch_size == 0)
                batch_start = host_page;
            batch_size += state.host_page_size;
        } else if (batch_size > 0) {
            decommit(state, batch_start, batch_size);
            batch_size = 0;
        }
        host_page = host_page_end;
    }

    if (batch_size > 0)
        decommit(state, batch_start, batch_size);
}

bool can_share_pages([[maybe_unused]] const MemState &state) {
#ifdef _WIN32
    // A view of a section can't go in the reservation of the memory, and it is 64 KiB aligned
    return false;
#else
    return true;
#endif
}

#ifndef _WIN32
// Makes a shared memory object of size bytes, or gives -1
static int create_shared_memory(uint32_t size) {
#ifdef __linux__
    // memfd_create, as a syscall since an old libc may not have it. MFD_CLOEXEC is 1.
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "vita3k-shared-pages", 1U));
#else
    static std::atomic<uint32_t> counter = 0;
    const std::string name = fmt::format("/vita3k-{}-{}", getpid(), counter++);
    const int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    // The object lives on as long as it is open or mapped
    if (fd != -1)
        shm_unlink(name.c_str());
#endif
    if (fd == -1) {
        LOG_ERROR("Failed to create shared memory: {}", get_error_msg());
        return -1;
    }
    if (ftruncate(fd, size) == -1) {
        LOG_ERROR("Failed to size shared memory: {}", get_error_msg());
        close(fd);
        return -1;
    }
    return fd;
}

// Drops the handles to the shared memory any of whose host pages are in the size bytes at address,
// with the state's mutex held. The addresses that show it keep it.
static void drop_shared_pages(MemState &state, Address address, uint64_t size) {
    auto it = state.shared_pages.upper_bound(address);
    if (it != state.shared_pages.begin() && std::prev(it)->first + static_cast<uint64_t>(std::prev(it)->second.size) > address)
        --it;
    while (it != state.shared_pages.end() && it->first < address + size) {
        close(it->second.fd);
        it = state.shared_pages.erase(it);
    }
}
#endif

bool share_pages(MemState &state, Address original, Address alias, uint32_t size) {
#ifdef _WIN32
    static_cast<void>(state);
    static_cast<void>(original);
    static_cast<void>(alias);
    static_cast<void>(size);
    return false;
#else
    const std::lock_guard<std::mutex> lock(state.mutex);
    const uint64_t host_page = state.host_page_size;
    assert(original % host_page == alias % host_page);
    const auto start = static_cast<Address>(align_down(static_cast<uint64_t>(original), host_page));
    const auto span = static_cast<uint32_t>(align(static_cast<uint64_t>(original) + size, host_page) - start);
    const Address alias_start = alias - (original - start);

    // The shared memory the pages are in already, from an earlier call
    auto it = state.shared_pages.upper_bound(start);
    off_t offset = 0;
    int fd = -1;
    if (it != state.shared_pages.begin() && std::prev(it)->first + static_cast<uint64_t>(std::prev(it)->second.size) >= static_cast<uint64_t>(start) + span) {
        --it;
        fd = it->second.fd;
        offset = start - it->first;
    } else {
        fd = create_shared_memory(span);
        if (fd == -1)
            return false;
        // The pages keep what they hold, which they give the shared memory with only read access
        // meanwhile. A guest write meanwhile faults, and the fault handler waits for the mutex.
        uint8_t *const host = &state.memory[start];
        bool ok = mprotect(host, span, PROT_READ) != -1;
        // Through a mapping of its own, since a shared memory object may not take a write
        void *const copy = ok ? mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        ok = copy != MAP_FAILED;
        if (ok) {
            std::memcpy(copy, host, span);
            munmap(copy, span);
        }
        ok = ok && mmap(host, span, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
        if (!ok) {
            LOG_ERROR("Failed to share pages at 0x{:X}: {}", start, get_error_msg());
            close(fd);
            // The pages are as they were, with their access back
            set_host_access(host, span, MemPerm::None);
            open_host_pages(state, start, span);
            return false;
        }
        // Each page has its access again
        open_host_pages(state, start, span);
        drop_shared_pages(state, start, span);
        state.shared_pages.emplace(start, SharedPages{ span, fd });
        state.pages_shared = true;
    }
    if (mmap(&state.memory[alias_start], span, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, offset) == MAP_FAILED) {
        LOG_ERROR("Failed to map shared pages at 0x{:X}: {}", alias_start, get_error_msg());
        return false;
    }
    return true;
#endif
}

uint32_t mem_available(MemState &state) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return state.allocator.free_slot_count(0, state.allocator.max_offset) * GUEST_PAGE_SIZE;
}

bool next_allocation(MemState &state, Address from, MemAllocation &allocation) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    // No memory before a game starts and after it ends
    if (!state.alloc_table)
        return false;
    const auto page_count = static_cast<uint32_t>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE);
    for (uint32_t page = from / GUEST_PAGE_SIZE + (from % GUEST_PAGE_SIZE != 0); page < page_count; page++) {
        if (!state.alloc_table[page].allocated)
            continue;
        allocation.address = page * GUEST_PAGE_SIZE;
        allocation.size = state.alloc_table[page].size * GUEST_PAGE_SIZE;
        const auto name = state.page_name_map.find(page);
        allocation.name = name == state.page_name_map.end() ? std::string() : name->second;
        return true;
    }
    return false;
}

void deinit_mem(MemState &state) {
    // Only when no later init took the handler
    MemState *served = &state;
    fault_state.compare_exchange_strong(served, nullptr);
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.protect_tree.clear();

    state.memory.reset();
    state.alloc_table.reset();
    state.allocator.reset();
    state.pages.reset();
    state.page_name_map.clear();
    state.page_table.reset();
    state.external_mapping.clear();
#ifndef _WIN32
    for (const auto &[address, shared] : state.shared_pages)
        close(shared.fd);
#endif
    state.shared_pages.clear();
    state.pages_shared = false;
    state.use_page_table = false;
    state.host_page_size = 0;
}

#ifdef _WIN32

static LONG WINAPI exception_handler(PEXCEPTION_POINTERS pExp) noexcept {
    if (pExp->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && IsDebuggerPresent()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto ptr = reinterpret_cast<uint8_t *>(pExp->ExceptionRecord->ExceptionInformation[1]);
    const bool is_writing = pExp->ExceptionRecord->ExceptionInformation[0] == 1;
    const bool is_executing = pExp->ExceptionRecord->ExceptionInformation[0] == 8;

    MemState *const state = fault_state;
    if (state && pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !is_executing) {
        if (handle_access_violation(*state, ptr, is_writing)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_fault_handler() {
    if (!AddVectoredExceptionHandler(1, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#else

static void signal_handler(int sig, siginfo_t *info, void *uct) noexcept {
    auto context = static_cast<ucontext_t *>(uct);

#ifdef __aarch64__
#ifdef __APPLE__
    const uint32_t esr = context->uc_mcontext->__es.__esr;
#else
    _aarch64_ctx *ctx = reinterpret_cast<_aarch64_ctx *>(context->uc_mcontext.__reserved);
    // get the ESR register
    while (ctx->magic != ESR_MAGIC) {
        if (ctx->magic == 0)
            [[unlikely]]
            raise(SIGTRAP);
        else
            [[likely]]
            ctx = reinterpret_cast<_aarch64_ctx *>(reinterpret_cast<uint8_t *>(ctx) + ctx->size);
    }

    const uint64_t esr = reinterpret_cast<esr_context *>(ctx)->esr;
#endif
    // https://developer.arm.com/documentation/ddi0595/2021-03/AArch64-Registers/ESR-EL1--Exception-Syndrome-Register--EL1-
    const uint32_t exception_class = static_cast<uint32_t>(esr) >> 26;
    const bool is_executing = (exception_class == 0b100000) || (exception_class == 0b100001);
    const bool is_data_abort = (exception_class == 0b100100) || (exception_class == 0b100101);
    const bool is_writing = is_data_abort && (esr & (1 << 6));
#else
#ifdef __APPLE__
    const uint64_t err = context->uc_mcontext->__es.__err;
#else
    const uint64_t err = context->uc_mcontext.gregs[REG_ERR];
#endif
    const bool is_executing = err & 0x10;
    const bool is_writing = err & 0x2;
#endif

    MemState *const state = fault_state;
    if (state && !is_executing) {
        if (handle_access_violation(*state, reinterpret_cast<uint8_t *>(info->si_addr), is_writing)) {
            return;
        }
    }

    LOG_CRITICAL("Unhandled access to 0x{:X}", reinterpret_cast<uintptr_t>(info->si_addr));
    raise(SIGTRAP);
    return;
}

static void install_fault_handler() {
    struct sigaction sa;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = signal_handler;
    if (sigaction(SIGSEGV, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
#ifdef __APPLE__
    // When accessing memory region which is PROT_NONE on macOS, it is raising SIGBUS not SIGSEGV.
    // So apply same signal handler to SIGBUS
    if (sigaction(SIGBUS, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler to SIGBUS");
    }
#endif
}

#endif

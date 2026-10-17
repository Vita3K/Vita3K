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
#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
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
#include <sys/mman.h>
#include <unistd.h>
#endif

constexpr size_t TOTAL_MEM_SIZE = GiB(4);
#ifdef NDEBUG
constexpr bool PAGE_NAME_TRACKING = false;
#else
constexpr bool PAGE_NAME_TRACKING = true;
#endif

static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name);
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm);
static void close_host_pages(MemState &state, Address address, uint32_t size);
static void protect_inner(MemState &state, Address addr, uint32_t size, MemPerm perm);
static void unprotect_inner(MemState &state, Address addr, uint32_t size);
static bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept;
static ProtectSegmentTrees::node_type end_protection(MemState &state, ProtectSegmentTrees::iterator it, Address vaddr, bool write);
static void run_resolves(const ProtectSegmentTrees::node_type &ended, Address vaddr, bool write);

struct FaultMapping {
    FaultMapping *next = nullptr;
    std::atomic<bool> active = false;
    std::atomic<uint32_t> readers = 0;
    bool available = true;
    uintptr_t begin = 0;
    uintptr_t end = 0;
};

struct FaultMemory {
    FaultMemory *next = nullptr;
    std::atomic<MemState *> state = nullptr;
    std::atomic<uint32_t> readers = 0;
    bool available = true;
    std::atomic<FaultMapping *> mappings = nullptr;
    std::vector<std::unique_ptr<FaultMapping>> owned_mappings;
};

static_assert(std::atomic<MemState *>::is_always_lock_free);
static_assert(std::atomic<FaultMemory *>::is_always_lock_free);
static_assert(std::atomic<FaultMapping *>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

static std::mutex fault_registry_mutex;
static std::atomic<FaultMemory *> fault_memories = nullptr;
static std::atomic<uint32_t> active_fault_dispatches = 0;

struct FaultRegistry {
    std::vector<std::unique_ptr<FaultMemory>> entries;

    ~FaultRegistry() {
        fault_memories.store(nullptr);
        while (active_fault_dispatches.load() != 0)
            std::this_thread::yield();
    }
};

// Published nodes remain allocated until shutdown and are reused only after readers drain.
static FaultRegistry fault_registry;
static std::once_flag fault_handler_once;
static bool fault_handler_installed = false;

static bool install_access_violation_handler();

static bool register_fault_memory(MemState &state) {
    std::call_once(fault_handler_once, [] { fault_handler_installed = install_access_violation_handler(); });
    if (!fault_handler_installed)
        return false;

    const std::lock_guard lock(fault_registry_mutex);
    FaultMemory *entry = nullptr;
    for (const auto &candidate : fault_registry.entries) {
        if (candidate->available) {
            entry = candidate.get();
            break;
        }
    }
    if (!entry) {
        auto candidate = std::make_unique<FaultMemory>();
        entry = candidate.get();
        entry->next = fault_memories.load();
        fault_registry.entries.push_back(std::move(candidate));
        fault_memories.store(entry);
    }
    entry->available = false;
    entry->state.store(&state);
    return true;
}

static void unregister_fault_memory(MemState &state) {
    FaultMemory *entry = nullptr;
    {
        const std::lock_guard lock(fault_registry_mutex);
        for (const auto &candidate : fault_registry.entries) {
            if (candidate->state.load() == &state) {
                entry = candidate.get();
                entry->state.store(nullptr);
                break;
            }
        }
    }
    if (!entry)
        return;

    while (entry->readers.load() != 0)
        std::this_thread::yield();

    const std::lock_guard lock(fault_registry_mutex);
    for (const auto &mapping : entry->owned_mappings) {
        mapping->active.store(false);
        mapping->available = true;
    }
    entry->available = true;
}

static FaultMemory *find_fault_memory_locked(MemState &state) {
    for (const auto &entry : fault_registry.entries) {
        if (entry->state.load() == &state)
            return entry.get();
    }
    return nullptr;
}

static void register_fault_mapping(MemState &state, uint8_t *address, uint32_t size) {
    const std::lock_guard lock(fault_registry_mutex);
    FaultMemory *entry = find_fault_memory_locked(state);
    assert(entry);
    if (!entry) {
        LOG_CRITICAL("Cannot register an external mapping for an unregistered memory state");
        return;
    }
    FaultMapping *mapping = nullptr;
    for (const auto &candidate : entry->owned_mappings) {
        if (candidate->available) {
            mapping = candidate.get();
            break;
        }
    }
    if (!mapping) {
        auto candidate = std::make_unique<FaultMapping>();
        mapping = candidate.get();
        mapping->next = entry->mappings.load();
        entry->owned_mappings.push_back(std::move(candidate));
        entry->mappings.store(mapping);
    }
    mapping->available = false;
    mapping->begin = reinterpret_cast<uintptr_t>(address);
    mapping->end = mapping->begin + size;
    mapping->active.store(true);
}

static void unregister_fault_mapping(MemState &state, uint8_t *address) {
    FaultMapping *mapping = nullptr;
    {
        const std::lock_guard lock(fault_registry_mutex);
        FaultMemory *entry = find_fault_memory_locked(state);
        if (entry) {
            for (const auto &candidate : entry->owned_mappings) {
                if (candidate->active.load() && candidate->begin == reinterpret_cast<uintptr_t>(address)) {
                    mapping = candidate.get();
                    mapping->active.store(false);
                    break;
                }
            }
        }
    }
    assert(mapping);
    if (!mapping) {
        LOG_CRITICAL("Cannot unregister an unknown external mapping");
        return;
    }
    while (mapping->readers.load() != 0)
        std::this_thread::yield();
    const std::lock_guard lock(fault_registry_mutex);
    mapping->available = true;
}

static bool dispatch_access_violation(uint8_t *address, bool write, bool log_unhandled = true) noexcept {
    struct DispatchGuard {
        DispatchGuard() { active_fault_dispatches.fetch_add(1); }
        ~DispatchGuard() { active_fault_dispatches.fetch_sub(1); }
    } guard;
    const uintptr_t fault = reinterpret_cast<uintptr_t>(address);
    bool any_match = false;
    for (FaultMemory *entry = fault_memories.load(); entry; entry = entry->next) {
        MemState *state = entry->state.load();
        if (!state)
            continue;
        // Pin the entry before dereferencing state; teardown waits for pinned handlers.
        entry->readers.fetch_add(1);
        if (entry->state.load() != state) {
            entry->readers.fetch_sub(1);
            continue;
        }

        const uintptr_t begin = reinterpret_cast<uintptr_t>(state->memory.get());
        bool matches = fault >= begin && fault - begin < TOTAL_MEM_SIZE;
        bool handled = matches && handle_access_violation(*state, address, write);
        if (!matches) {
            for (FaultMapping *mapping = entry->mappings.load(); mapping; mapping = mapping->next) {
                if (!mapping->active.load())
                    continue;
                mapping->readers.fetch_add(1);
                if (mapping->active.load()) {
                    matches = fault >= mapping->begin && fault < mapping->end;
                    if (matches)
                        handled = handle_access_violation(*state, address, write);
                }
                mapping->readers.fetch_sub(1);
                if (matches)
                    break;
            }
        }
        any_match |= matches;
        entry->readers.fetch_sub(1);
        if (handled)
            return true;
    }
    if (log_unhandled) {
        if (any_match) {
            LOG_CRITICAL("Host {} access violation at {} matched a MemState reservation or external mapping, but all handlers declined it",
                write ? "write" : "read", log_hex(fault));
        } else {
            LOG_CRITICAL("Host {} access violation at {} did not match any MemState reservation or external mapping",
                write ? "write" : "read", log_hex(fault));
        }
    }
    return false;
}

void notify_write_access(uint8_t *address) noexcept {
    static_cast<void>(dispatch_access_violation(address, true, false));
}

static void delete_memory(uint8_t *memory);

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

    // The null pages are an allocation that is never mapped to the guest, so every access to them
    // faults
    const Address null_address = alloc_inner(state, 0, state.host_page_size / GUEST_PAGE_SIZE, "null");
    assert(null_address == 0);

    state.use_page_table = use_page_table;
    if (use_page_table) {
        state.page_table = PageTable(new PagePtr[TOTAL_MEM_SIZE / GUEST_PAGE_SIZE]);
        // we use an absolute offset (it is faster), so each entry is the same
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / GUEST_PAGE_SIZE, state.memory.get());
        std::fill_n(state.page_table.get(), state.host_page_size / GUEST_PAGE_SIZE, nullptr);
    }

    if (!register_fault_memory(state)) {
        deinit_mem(state);
        return false;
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
    return addr >= state.host_page_size && guest_may(state, page_num, page_num + 1, MemPerm::ReadOnly);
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
    size = static_cast<uint32_t>(std::min<uint64_t>(size, TOTAL_MEM_SIZE - uint64_t(addr)));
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
        if (uint64_t(dst) + copied >= TOTAL_MEM_SIZE)
            return false;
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
        if (uint64_t(src) + copied >= TOTAL_MEM_SIZE)
            return -1;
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

uint64_t pin_guest_memory(MemState &state, std::span<const GuestMemoryRange> ranges) {
    const std::scoped_lock lock(state.generation_mutex, state.mutex);
    if (!state.memory || !state.alloc_table)
        return 0;
    for (const GuestMemoryRange &range : ranges) {
        if (range.size == 0)
            continue;
        const uint64_t end = uint64_t(range.address) + range.size;
        if (range.address < state.host_page_size || end > TOTAL_MEM_SIZE)
            return 0;
        for (const auto &[base, size] : state.retiring_external_ranges) {
            if (uint64_t(base) < end && uint64_t(base) + size > range.address)
                return 0;
        }
        const uint32_t first = range.address / STANDARD_PAGE_SIZE;
        const uint32_t last = static_cast<uint32_t>((end + STANDARD_PAGE_SIZE - 1) / STANDARD_PAGE_SIZE);
        if (state.allocator.free_slot_count(first, last) != 0)
            return 0;
    }
    if (state.next_pin == 0)
        return 0;
    const uint64_t pin = state.next_pin++;
    state.pinned_ranges.emplace(pin, std::vector<GuestMemoryRange>(ranges.begin(), ranges.end()));
    return pin;
}

void unpin_guest_memory(MemState &state, uint64_t pin) {
    {
        const std::lock_guard lock(state.generation_mutex);
        state.pinned_ranges.erase(pin);
    }
    state.pins_changed.notify_all();
}

bool prepare_guest_memory_write(MemState &state, Address destination, uint32_t size) {
    if (!size)
        return true;
    const uint64_t end = uint64_t(destination) + size;
    if (end > (uint64_t{ 1 } << 32))
        return false;

    while (true) {
        ProtectSegmentTrees::node_type ended;
        Address fault = destination;
        {
            const std::lock_guard lock(state.mutex);
            auto it = state.protect_tree.begin();
            while (it != state.protect_tree.end()
                && (uint64_t(it->first) >= end || uint64_t(it->first) + it->second.size <= destination))
                ++it;
            if (it == state.protect_tree.end())
                return true;
            fault = std::max(it->first, destination);
            ended = end_protection(state, it, fault, true);
        }
        run_resolves(ended, fault, true);
    }
}

bool write_pinned_guest_memory_ranges(MemState &state, GuestMemoryRange destination, const uint8_t *source, std::span<const GuestMemoryRange> ranges) {
    const uint64_t end = uint64_t(destination.address) + destination.size;
    if ((!source && destination.size) || end > TOTAL_MEM_SIZE)
        return false;
    for (const auto &range : ranges) {
        if (range.address < destination.address || uint64_t(range.address) + range.size > end)
            return false;
    }

    while (true) {
        if (!prepare_guest_memory_write(state, destination.address, destination.size))
            return false;

        const std::lock_guard lock(state.mutex);
        if (!is_writable_addr_len(state, destination.address, destination.size))
            return false;
        const bool protected_range = std::any_of(state.protect_tree.begin(), state.protect_tree.end(), [&](const auto &entry) {
            const auto &[start, segment] = entry;
            return (segment.perm == MemPerm::None || segment.perm == MemPerm::ReadOnly)
                && uint64_t(start) < end && uint64_t(start) + segment.size > destination.address;
        });
        if (protected_range)
            continue;

        for (const auto &range : ranges) {
            if (range.size && !copy_to_guest(state, range.address, source + (range.address - destination.address), range.size))
                return false;
        }
        return true;
    }
}

bool read_guest_memory(MemState &state, Address source, void *destination, uint32_t size) {
    if (!size)
        return true;
    if (!destination)
        return false;
    const GuestMemoryRange range{ source, size };
    const uint64_t pin = pin_guest_memory(state, std::span(&range, 1));
    if (!pin)
        return false;
    bool readable = true;
    {
        const std::lock_guard lock(state.mutex);
        const uint64_t end = uint64_t(source) + size;
        for (const auto &[start, segment] : state.protect_tree) {
            if ((segment.perm == MemPerm::None || segment.perm == MemPerm::WriteOnly)
                && uint64_t(start) < end && uint64_t(start) + segment.size > source) {
                readable = false;
                break;
            }
        }
        if (readable) {
            auto *bytes = static_cast<uint8_t *>(destination);
            for (uint32_t offset = 0; offset < size;) {
                const Address address = source + offset;
                const uint32_t chunk = std::min(size - offset, STANDARD_PAGE_SIZE - (address & (STANDARD_PAGE_SIZE - 1)));
                std::memcpy(bytes + offset, Ptr<const uint8_t>(address).get(state), chunk);
                offset += chunk;
            }
        }
    }
    unpin_guest_memory(state, pin);
    return readable;
}

bool compare_guest_memory(MemState &state, Address left, Address right, uint32_t size, bool stop_at_null, int &result) {
    result = 0;
    std::array<uint8_t, 256> left_bytes{};
    std::array<uint8_t, 256> right_bytes{};
    uint64_t left_pos = left;
    uint64_t right_pos = right;
    while (size) {
        if (left_pos >= TOTAL_MEM_SIZE || right_pos >= TOTAL_MEM_SIZE)
            return false;
        const uint32_t count = std::min({ size, static_cast<uint32_t>(left_bytes.size()),
            STANDARD_PAGE_SIZE - (static_cast<uint32_t>(left_pos) & (STANDARD_PAGE_SIZE - 1)),
            STANDARD_PAGE_SIZE - (static_cast<uint32_t>(right_pos) & (STANDARD_PAGE_SIZE - 1)) });
        if (!read_guest_memory(state, static_cast<Address>(left_pos), left_bytes.data(), count) || !read_guest_memory(state, static_cast<Address>(right_pos), right_bytes.data(), count))
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            if (left_bytes[i] != right_bytes[i]) {
                result = static_cast<int>(left_bytes[i]) - static_cast<int>(right_bytes[i]);
                return true;
            }
            if (stop_at_null && left_bytes[i] == 0)
                return true;
        }
        left_pos += count;
        right_pos += count;
        size -= count;
    }
    return true;
}

bool write_guest_memory_padded(MemState &state, Address destination, const void *source, uint32_t source_size, uint32_t size) {
    if (source_size > size || (source_size && !source))
        return false;
    if (!size)
        return true;
    const GuestMemoryRange range{ destination, size };
    const uint64_t pin = pin_guest_memory(state, std::span(&range, 1));
    if (!pin)
        return false;
    bool writable = true;
    {
        const std::lock_guard lock(state.mutex);
        writable = is_writable_addr_len(state, destination, size);
        const uint64_t end = uint64_t(destination) + size;
        for (const auto &[start, segment] : state.protect_tree) {
            if ((segment.perm == MemPerm::None || segment.perm == MemPerm::ReadOnly)
                && uint64_t(start) < end && uint64_t(start) + segment.size > destination) {
                writable = false;
                break;
            }
        }
        if (writable) {
            const auto *bytes = static_cast<const uint8_t *>(source);
            for (uint32_t offset = 0; offset < size;) {
                const Address address = destination + offset;
                const uint32_t chunk = std::min(size - offset, STANDARD_PAGE_SIZE - (address & (STANDARD_PAGE_SIZE - 1)));
                const uint32_t copied = offset < source_size ? std::min(chunk, source_size - offset) : 0;
                auto *target = Ptr<uint8_t>(address).get(state);
                if (copied)
                    std::memcpy(target, bytes + offset, copied);
                std::memset(target + copied, 0, chunk - copied);
                offset += chunk;
            }
        }
    }
    unpin_guest_memory(state, pin);
    return writable;
}

bool write_guest_memory(MemState &state, Address destination, const void *source, uint32_t size) {
    return write_guest_memory_padded(state, destination, source, size, size);
}

bool write_guest_memory_with_cache_invalidation(MemState &state, Address destination, const void *source, uint32_t size) {
    if (!size)
        return true;
    if (!source)
        return false;
    const GuestMemoryRange range{ destination, size };
    const uint64_t pin = pin_guest_memory(state, std::span(&range, 1));
    if (!pin)
        return false;
    bool writable = true;
    std::vector<std::pair<ProtectSegmentTrees::node_type, Address>> ended;
    {
        const std::lock_guard lock(state.mutex);
        writable = is_writable_addr_len(state, destination, size);
        const uint64_t end = uint64_t(destination) + size;
        for (const auto &[start, segment] : state.protect_tree) {
            if (uint64_t(start) >= end || uint64_t(start) + segment.size <= destination || segment.perm == MemPerm::ReadWrite)
                continue;
            if (segment.perm != MemPerm::ReadOnly || std::any_of(segment.blocks.begin(), segment.blocks.end(), [](const auto &block) { return !block.second.cache_invalidation; })) {
                writable = false;
                break;
            }
            if (state.use_page_table) {
                const uint64_t first = uint64_t(start) / STANDARD_PAGE_SIZE;
                const uint64_t last = (uint64_t(start) + segment.size - 1) / STANDARD_PAGE_SIZE;
                for (uint64_t page = first + 1; page <= last; ++page) {
                    if (state.page_table[page] != state.page_table[first]) {
                        writable = false;
                        break;
                    }
                }
                if (!writable)
                    break;
            }
        }
        if (writable) {
            for (auto it = state.protect_tree.begin(); it != state.protect_tree.end();) {
                const Address start = it->first;
                auto &segment = it->second;
                if (uint64_t(start) >= end || uint64_t(start) + segment.size <= destination || segment.perm == MemPerm::ReadWrite) {
                    ++it;
                    continue;
                }
                const Address fault = std::max(start, destination);
                auto current = it++;
                ended.emplace_back(end_protection(state, current, fault, true), fault);
            }
            const auto *bytes = static_cast<const uint8_t *>(source);
            for (uint32_t offset = 0; offset < size;) {
                const Address address = destination + offset;
                const uint32_t chunk = std::min(size - offset, STANDARD_PAGE_SIZE - (address & (STANDARD_PAGE_SIZE - 1)));
                std::memcpy(Ptr<uint8_t>(address).get(state), bytes + offset, chunk);
                offset += chunk;
            }
        }
    }
    unpin_guest_memory(state, pin);
    for (const auto &[segment, fault] : ended)
        run_resolves(segment, fault, true);
    return writable;
}

bool copy_guest_memory(MemState &state, Address destination, Address source, uint32_t size) {
    if (!size)
        return true;
    const uint64_t source_end = uint64_t(source) + size;
    const uint64_t destination_end = uint64_t(destination) + size;
    if (!source || !destination || (source < destination_end && destination < source_end))
        return false;
    const std::array<GuestMemoryRange, 2> ranges{ GuestMemoryRange{ source, size }, GuestMemoryRange{ destination, size } };
    const uint64_t pin = pin_guest_memory(state, ranges);
    if (!pin)
        return false;
    if (!is_writable_addr_len(state, destination, size)) {
        unpin_guest_memory(state, pin);
        return false;
    }
    uint32_t offset = 0;
    while (offset < size) {
        const Address from = source + offset;
        const Address to = destination + offset;
        const uint32_t chunk = std::min({ size - offset, STANDARD_PAGE_SIZE - (from & (STANDARD_PAGE_SIZE - 1)),
            STANDARD_PAGE_SIZE - (to & (STANDARD_PAGE_SIZE - 1)) });
        std::memcpy(Ptr<uint8_t>(to).get(state), Ptr<const uint8_t>(from).get(state), chunk);
        offset += chunk;
    }
    unpin_guest_memory(state, pin);
    return true;
}

bool move_guest_memory(MemState &state, Address destination, Address source, uint32_t size) {
    if (!size)
        return true;
    const std::array<GuestMemoryRange, 2> ranges{ GuestMemoryRange{ source, size }, GuestMemoryRange{ destination, size } };
    const uint64_t pin = pin_guest_memory(state, ranges);
    if (!pin)
        return false;
    if (!is_writable_addr_len(state, destination, size)) {
        unpin_guest_memory(state, pin);
        return false;
    }
    if (destination > source && uint64_t(destination) < uint64_t(source) + size) {
        uint32_t remaining = size;
        while (remaining) {
            const Address from = source + remaining - 1;
            const Address to = destination + remaining - 1;
            const uint32_t chunk = std::min({ remaining, (from & (STANDARD_PAGE_SIZE - 1)) + 1,
                (to & (STANDARD_PAGE_SIZE - 1)) + 1 });
            std::memmove(Ptr<uint8_t>(to - chunk + 1).get(state), Ptr<const uint8_t>(from - chunk + 1).get(state), chunk);
            remaining -= chunk;
        }
    } else {
        uint32_t offset = 0;
        while (offset < size) {
            const Address from = source + offset;
            const Address to = destination + offset;
            const uint32_t chunk = std::min({ size - offset, STANDARD_PAGE_SIZE - (from & (STANDARD_PAGE_SIZE - 1)),
                STANDARD_PAGE_SIZE - (to & (STANDARD_PAGE_SIZE - 1)) });
            std::memmove(Ptr<uint8_t>(to).get(state), Ptr<const uint8_t>(from).get(state), chunk);
            offset += chunk;
        }
    }
    unpin_guest_memory(state, pin);
    return true;
}

bool fill_guest_memory(MemState &state, Address destination, uint8_t value, uint32_t size) {
    if (!size)
        return true;
    const GuestMemoryRange range{ destination, size };
    const uint64_t pin = pin_guest_memory(state, std::span(&range, 1));
    if (!pin)
        return false;
    if (!is_writable_addr_len(state, destination, size)) {
        unpin_guest_memory(state, pin);
        return false;
    }
    uint32_t offset = 0;
    while (offset < size) {
        const Address to = destination + offset;
        const uint32_t chunk = std::min(size - offset, STANDARD_PAGE_SIZE - (to & (STANDARD_PAGE_SIZE - 1)));
        std::memset(Ptr<uint8_t>(to).get(state), value, chunk);
        offset += chunk;
    }
    unpin_guest_memory(state, pin);
    return true;
}

// Takes free pages from start_page, filled with zeros and not mapped to the guest.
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
static bool set_host_access(uint8_t *start, size_t size, MemPerm perm, [[maybe_unused]] bool copy_on_write = false) {
#ifdef _WIN32
    DWORD old_protect = 0;
    const DWORD protection = perm == MemPerm::None ? PAGE_NOACCESS : (perm == MemPerm::ReadOnly ? PAGE_READONLY : (copy_on_write ? PAGE_WRITECOPY : PAGE_READWRITE));
    const BOOL ret = VirtualProtect(start, size, protection, &old_protect);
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

static auto external_mapping_for_host(const MemState &state, const uint8_t *address) {
    const uintptr_t host_address = reinterpret_cast<uintptr_t>(address);
    const auto it = state.external_mapping.lower_bound(host_address);
    if (it == state.external_mapping.end() || host_address - it->first >= it->second.size)
        return state.external_mapping.end();
    return it;
}

// Sets the access the host has to the host pages that hold the size bytes at addr of the memory at
// base. A host page with no page mapped to the guest is left alone, so it stays with no access all along.
static bool set_host_access(MemState &state, uint8_t *base, Address addr, uint32_t size, MemPerm perm) {
    uint8_t *const target = &base[addr];
    const auto begin = reinterpret_cast<uint8_t *>(align_down(reinterpret_cast<uintptr_t>(target), state.host_page_size));
    const auto end = reinterpret_cast<uint8_t *>(align(reinterpret_cast<uintptr_t>(target + size), state.host_page_size));
    const size_t host_page = state.host_page_size;
    const auto mapping = external_mapping_for_host(state, target);
    const bool copy_on_write = mapping != state.external_mapping.end() && mapping->second.copy_on_write;
    bool ok = true;
    // One call for each run of host pages between the ones left alone
    for (uint8_t *page = begin; page < end; page += host_page) {
        if (is_closed_host_page(state, page - base))
            continue;
        uint8_t *const run_start = page;
        while (page + host_page < end && !is_closed_host_page(state, page + host_page - base))
            page += host_page;
        ok &= set_host_access(run_start, page + host_page - run_start, perm, copy_on_write);
    }
    return ok;
}

static bool set_guest_host_access(MemState &state, Address addr, uint32_t size, MemPerm perm) {
    bool ok = true;
    for (uint32_t offset = 0; offset < size;) {
        const Address current = addr + offset;
        uint32_t length = host_run_len(state, current, size - offset);
        // Null page-table entries deliberately have no host mapping to protect.
        if (uint8_t *const base = host_base(state, current)) {
            const auto mapping = external_mapping_for_host(state, base + current);
            if (mapping != state.external_mapping.end())
                length = static_cast<uint32_t>(std::min<uint64_t>(length, mapping->second.size - (reinterpret_cast<uintptr_t>(base + current) - mapping->first)));
            ok &= set_host_access(state, base, current, length, perm);
        }
        offset += length;
    }
    return ok;
}

static void unprotect_inner(MemState &state, Address addr, uint32_t size) {
    if (set_guest_host_access(state, addr, size, MemPerm::ReadWrite))
        note_protected_pages(state, addr, size, false);
}

static void protect_inner(MemState &state, Address addr, uint32_t size, const MemPerm perm) {
    note_protected_pages(state, addr, size, true);
    set_guest_host_access(state, addr, size, perm);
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
    if (state.use_page_table && fault_addr >= memory_addr && fault_addr < memory_addr + TOTAL_MEM_SIZE) {
        uint8_t *page_table_entry = state.page_table[vaddr / KiB(4)];
        const uintptr_t mapped_addr = page_table_entry ? reinterpret_cast<uintptr_t>(page_table_entry + vaddr) : 0;
        if (mapped_addr != fault_addr) {
            auto mapping_it = state.external_mapping.lower_bound(mapped_addr);
            if (page_table_entry && mapping_it != state.external_mapping.end() && mapped_addr < mapping_it->first + mapping_it->second.size) {
                LOG_CRITICAL("Guest {} at {} faulted in the reserved address space (host {}); the page table maps it to {} via external mapping {}+{}",
                    write ? "write" : "read", log_hex(vaddr), log_hex(fault_addr), log_hex(mapped_addr),
                    log_hex(mapping_it->second.address), log_hex(mapping_it->second.size));
            } else {
                LOG_CRITICAL("Guest {} at {} faulted in the reserved address space (host {}); page-table target is {} with no matching external mapping",
                    write ? "write" : "read", log_hex(vaddr), log_hex(fault_addr), log_hex(mapped_addr));
            }
            return false;
        }
    }

    // Another thread's fault gave the page back already
    if (!(state.pages[vaddr / GUEST_PAGE_SIZE].load() & PAGE_PROTECTED))
        return true;

    const auto it = state.protect_tree.lower_bound(vaddr);
    if (it == state.protect_tree.end() || vaddr >= it->first + it->second.size) {
        // Protected with no segment, like the memory behind an external mapping
        unprotect_inner(state, align_down(vaddr, state.host_page_size), state.host_page_size);
        LOG_CRITICAL("Unhandled protected {} access to valid address=0x{:X}", write ? "write" : "read", vaddr);
        return true;
    }

    const ProtectSegmentTrees::node_type ended = end_protection(state, it, vaddr, write);

    // The memory is accessible now, so what the resolve callbacks wait for can write to it
    lock.unlock();
    run_resolves(ended, vaddr, write);

    return true;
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

bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve, bool cache_invalidation) {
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
    block.cache_invalidation = cache_invalidation;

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

bool is_protecting(MemState &state, Address addr, MemPerm *perm) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    if (it == state.protect_tree.end() || addr >= it->first + static_cast<uint64_t>(it->second.size))
        return false;
    if (perm)
        *perm = it->second.perm;
    return true;
}

bool is_protecting_reads(MemState &state, Address addr) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    return it != state.protect_tree.end() && addr < it->first + it->second.size && it->second.perm == MemPerm::None;
}

std::pair<Address, Address> get_protected_range(MemState &state, Address begin, Address end) {
    begin = align_down(begin, state.host_page_size);
    end = align(end, state.host_page_size);
    const std::lock_guard<std::mutex> lock(state.mutex);
    // The tree goes from the highest protection down
    Address first = begin;
    Address last = end;
    for (auto it = state.protect_tree.lower_bound(end - 1); it != state.protect_tree.end() && it->first + it->second.size > begin; ++it) {
        first = std::min(first, it->first);
        last = std::max(last, it->first + it->second.size);
    }
    return { first, last };
}

static bool discard_private_host_memory(uint8_t *address, uint32_t size) {
#ifdef _WIN32
    if (!VirtualFree(address, size, MEM_DECOMMIT)) {
        LOG_ERROR("Cannot decommit replaced guest memory: {}", get_error_msg());
        return false;
    }
#else
    if (mprotect(address, size, PROT_NONE) != 0) {
        LOG_ERROR("Cannot protect replaced guest memory: {}", get_error_msg());
        return false;
    }
    if (madvise(address, size, MADV_DONTNEED) != 0) {
        LOG_ERROR("Cannot discard replaced guest memory: {}", get_error_msg());
        if (mprotect(address, size, PROT_READ | PROT_WRITE) != 0)
            LOG_CRITICAL("Cannot restore guest memory after discard failure: {}", get_error_msg());
        return false;
    }
#endif
    return true;
}

static bool restore_private_host_memory(uint8_t *address, uint32_t size) {
#ifdef _WIN32
    if (VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != address) {
        LOG_ERROR("Cannot recommit replaced guest memory: {}", get_error_msg());
        return false;
    }
#else
    if (mprotect(address, size, PROT_READ | PROT_WRITE) != 0) {
        LOG_ERROR("Cannot restore replaced guest memory: {}", get_error_msg());
        return false;
    }
#endif
    return true;
}

static bool map_external_memory_impl(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr, bool copy_existing, std::shared_ptr<void> lifetime = {}, bool may_have_writable_aliases = false, bool prevent_overlays = false, bool copy_on_write = false) {
    const uint64_t end = uint64_t(addr) + size;
    if (!mem.use_page_table || !addr_ptr || !size || addr % GUEST_PAGE_SIZE || size % GUEST_PAGE_SIZE || end > TOTAL_MEM_SIZE) {
        LOG_ERROR("Invalid external mapping at {} size {}", log_hex(addr), log_hex(size));
        return false;
    }
    {
        std::unique_lock lock(mem.generation_mutex);
        for (const auto &[base, length] : mem.retiring_external_ranges) {
            if (uint64_t(base) < end && uint64_t(base) + length > addr) {
                LOG_ERROR("Cannot map external memory while the guest range at {} is changing", log_hex(base));
                return false;
            }
        }
        {
            const std::lock_guard memory_lock(mem.mutex);
            for (const auto &[_, mapping] : mem.external_mapping) {
                if (mapping.prevent_overlays && uint64_t(mapping.address) < end && uint64_t(mapping.address) + mapping.size > addr) {
                    LOG_ERROR("Cannot overlay stable external memory at {}", log_hex(mapping.address));
                    return false;
                }
            }
        }
        mem.retiring_external_ranges.emplace(addr, size);
        mem.pins_changed.wait(lock, [&] {
            for (const auto &[_, ranges] : mem.pinned_ranges) {
                for (const auto &range : ranges) {
                    if (range.size && uint64_t(range.address) < end && uint64_t(range.address) + range.size > addr)
                        return false;
                }
            }
            return true;
        });
    }

    const bool prepared = prepare_guest_memory_write(mem, addr, size);
    const std::scoped_lock lock(mem.generation_mutex, mem.mutex);
    if (!prepared || !is_valid_addr_len(mem, addr, size) || find_protection(mem, addr, size, true) != mem.protect_tree.end()) {
        LOG_ERROR("Cannot map inaccessible or protected guest memory at {}", log_hex(addr));
        mem.retiring_external_ranges.erase(addr);
        return false;
    }
    const uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    if (mem.external_mapping.contains(addr_value)) {
        LOG_ERROR("External memory {} is already mapped", static_cast<const void *>(addr_ptr));
        mem.retiring_external_ranges.erase(addr);
        return false;
    }
    uint8_t *page_table_entry = addr_ptr - addr;
    MemExternalMapping mapping{ addr, size };
    mapping.lifetime = std::move(lifetime);
    mapping.may_have_writable_aliases = may_have_writable_aliases;
    mapping.prevent_overlays = prevent_overlays;
    mapping.copy_on_write = copy_on_write;
    const uint32_t page_count = size / KiB(4);
    mapping.previous_page_table_entries.reserve(page_count);
    for (int block = 0; block < size / KiB(4); block++) {
        const uint32_t page_index = addr / KiB(4) + block;
        mapping.previous_page_table_entries.push_back(mem.page_table[page_index]);
    }
    if (prevent_overlays && !copy_existing && addr % mem.host_page_size == 0 && size % mem.host_page_size == 0
        && std::all_of(mapping.previous_page_table_entries.begin(), mapping.previous_page_table_entries.end(), [&](uint8_t *entry) { return entry == mem.memory.get(); })) {
        if (!discard_private_host_memory(mem.memory.get() + addr, size)) {
            mem.retiring_external_ranges.erase(addr);
            return false;
        }
        mapping.previous_memory_discarded = true;
    }
    for (uint32_t block = 0; block < page_count; block++) {
        const uint32_t page_index = addr / KiB(4) + block;
        uint8_t *previous_page_table_entry = mapping.previous_page_table_entries[block];
        if (copy_existing) {
            // Guest code must not write the range while its backing is replaced.
            memcpy(addr_ptr + block * KiB(4), previous_page_table_entry + addr + block * KiB(4), KiB(4));
        }
        mem.page_table[page_index] = page_table_entry;
    }

    const uint64_t closed_start = align(static_cast<uint64_t>(addr), static_cast<uint64_t>(mem.host_page_size));
    const uint64_t closed_end = align_down(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(mem.host_page_size));
    if (!mapping.previous_memory_discarded && closed_start < closed_end) {
        set_host_access(mem, mem.memory.get(), static_cast<Address>(closed_start), static_cast<uint32_t>(closed_end - closed_start), MemPerm::None);
    }

    mem.external_mapping.emplace(addr_value, std::move(mapping));
    if (may_have_writable_aliases) {
        mem.writable_alias_mapping_count.fetch_add(1, std::memory_order_release);
        mem.writable_aliases->generation.fetch_add(1, std::memory_order_release);
    }
    register_fault_mapping(mem, addr_ptr, size);
    mem.retiring_external_ranges.erase(addr);
    return true;
}

bool add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr) {
    return map_external_memory_impl(mem, addr, size, addr_ptr, true);
}

bool map_external_memory(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr, std::shared_ptr<void> lifetime, bool may_have_writable_aliases, bool prevent_overlays, bool copy_on_write) {
    return map_external_memory_impl(mem, addr, size, addr_ptr, false, std::move(lifetime), may_have_writable_aliases, prevent_overlays, copy_on_write);
}

namespace {
struct WritableMemoryAliasLease {
    std::shared_ptr<WritableMemoryAliases> aliases;
    std::pair<Address, uint32_t> range;

    WritableMemoryAliasLease(std::shared_ptr<WritableMemoryAliases> aliases, Address addr, uint32_t size)
        : aliases(std::move(aliases))
        , range(addr, size) {
        const std::lock_guard lock(this->aliases->mutex);
        ++this->aliases->ranges[range];
        this->aliases->count.fetch_add(1, std::memory_order_release);
        this->aliases->generation.fetch_add(1, std::memory_order_release);
    }

    ~WritableMemoryAliasLease() {
        const std::lock_guard lock(aliases->mutex);
        const auto it = aliases->ranges.find(range);
        assert(it != aliases->ranges.end() && it->second);
        if (--it->second == 0)
            aliases->ranges.erase(it);
        aliases->count.fetch_sub(1, std::memory_order_release);
        aliases->generation.fetch_add(1, std::memory_order_release);
    }
};
} // namespace

std::shared_ptr<void> register_writable_memory_alias(MemState &mem, Address addr, uint32_t size) {
    if (!size || uint64_t(addr) + size > TOTAL_MEM_SIZE) {
        LOG_ERROR("Invalid writable alias range at {} size {}", log_hex(addr), log_hex(size));
        return {};
    }
    return std::make_shared<WritableMemoryAliasLease>(mem.writable_aliases, addr, size);
}

uint64_t writable_memory_alias_generation(MemState &mem) {
    return mem.writable_aliases->generation.load(std::memory_order_acquire);
}

bool has_writable_memory_alias(MemState &mem, Address addr, uint32_t size) {
    if (!size)
        return false;
    const uint64_t end = uint64_t(addr) + size;
    const auto aliases = mem.writable_aliases;
    if (aliases->count.load(std::memory_order_acquire)) {
        const std::lock_guard lock(aliases->mutex);
        for (const auto &[range, count] : aliases->ranges) {
            if (count && uint64_t(range.first) < end && uint64_t(range.first) + range.second > addr)
                return true;
        }
    }
    if (!mem.writable_alias_mapping_count.load(std::memory_order_acquire))
        return false;
    const std::lock_guard lock(mem.mutex);
    for (const auto &[host_address, mapping] : mem.external_mapping) {
        if (mapping.may_have_writable_aliases && uint64_t(mapping.address) < end && uint64_t(mapping.address) + mapping.size > addr)
            return true;
    }
    return false;
}

bool remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size) {
    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    MemExternalMapping mapping;
    if (mem.use_page_table) {
        std::unique_lock generation_lock(mem.generation_mutex);
        {
            const std::lock_guard protection_lock(mem.mutex);
            const auto it = mem.external_mapping.find(addr_value);
            if (it == mem.external_mapping.end()) {
                LOG_ERROR("Cannot remove an unknown external mapping at {}", static_cast<const void *>(addr_ptr));
                return false;
            }
            const auto &current = it->second;
            const uint8_t *expected_entry = addr_ptr - current.address;
            const uint32_t page_count = current.size / KiB(4);
            if (current.previous_page_table_entries.size() != page_count) {
                LOG_ERROR("External mapping at {} has an invalid page-table history", log_hex(current.address));
                return false;
            }
            for (uint32_t page = 0; page < page_count; ++page) {
                if (mem.page_table[current.address / KiB(4) + page] != expected_entry) {
                    LOG_ERROR("External mapping at {} is still overlaid by another mapping", log_hex(current.address));
                    return false;
                }
            }
            if (!mem.retiring_external_ranges.emplace(current.address, current.size).second) {
                LOG_ERROR("External mapping at {} is already being unmapped", log_hex(current.address));
                return false;
            }
            mapping.address = current.address;
            mapping.size = current.size;
        }
        const uint64_t end = uint64_t(mapping.address) + mapping.size;
        mem.pins_changed.wait(generation_lock, [&] {
            for (const auto &[_, ranges] : mem.pinned_ranges) {
                for (const auto &range : ranges) {
                    if (range.size && uint64_t(range.address) < end && uint64_t(range.address) + range.size > mapping.address)
                        return false;
                }
            }
            return true;
        });
        generation_lock.unlock();
        unregister_fault_mapping(mem, addr_ptr);
    }
    bool mapping_valid = true;
    {
        const std::scoped_lock lock(mem.generation_mutex, mem.mutex);
        if (mem.use_page_table) {
            auto it = mem.external_mapping.find(addr_value);
            assert(it != mem.external_mapping.end());

            mapping = it->second;
            const uint32_t page_count = mapping.size / KiB(4);
            const uint8_t *expected_page_table_entry = addr_ptr - mapping.address;
            if (mapping.previous_page_table_entries.size() != page_count) {
                LOG_ERROR("External mapping at {} has an invalid page-table history", log_hex(mapping.address));
                mapping_valid = false;
            } else {
                for (uint32_t block = 0; block < page_count; block++) {
                    if (mem.page_table[mapping.address / KiB(4) + block] != expected_page_table_entry) {
                        LOG_ERROR("External mapping at {} is still overlaid by another mapping", log_hex(mapping.address));
                        mapping_valid = false;
                        break;
                    }
                }
            }
            if (mapping_valid && mapping.previous_memory_discarded
                && !restore_private_host_memory(mem.memory.get() + mapping.address, mapping.size))
                mapping_valid = false;
        } else {
            mapping.address = static_cast<Address>(addr_ptr - mem.memory.get());
            mapping.size = size;
        }

        if (mapping_valid) {
            // End protections only on the affected host pages, retaining their outside parts.
            remove_protect_inner(mem, mapping.address, mapping.size);

            if (mem.use_page_table) {
                const uint32_t page_count = mapping.size / KiB(4);
                for (uint32_t block = 0; block < page_count; block++) {
                    const Address page_address = mapping.address + block * KiB(4);
                    uint8_t *previous_page_table_entry = mapping.previous_page_table_entries[block];
                    if (previous_page_table_entry == mem.memory.get())
                        set_host_access(mem, mem.memory.get(), page_address, GUEST_PAGE_SIZE, MemPerm::ReadWrite);
                    else
                        set_host_access(mem, previous_page_table_entry, page_address, GUEST_PAGE_SIZE, MemPerm::ReadWrite);
                    // Copy back into the backing that was active before this mapping.
                    memcpy(previous_page_table_entry + page_address, addr_ptr + block * KiB(4), KiB(4));
                    if (previous_page_table_entry != mem.memory.get())
                        set_host_access(mem, mem.memory.get(), page_address, GUEST_PAGE_SIZE, MemPerm::None);
                    mem.page_table[page_address / KiB(4)] = previous_page_table_entry;
                }
                mem.external_mapping.erase(addr_value);
                if (mapping.may_have_writable_aliases) {
                    mem.writable_alias_mapping_count.fetch_sub(1, std::memory_order_release);
                    mem.writable_aliases->generation.fetch_add(1, std::memory_order_release);
                }
            }
        }
        if (mem.use_page_table)
            mem.retiring_external_ranges.erase(mapping.address);
    }
    if (!mapping_valid && mem.use_page_table)
        register_fault_mapping(mem, addr_ptr, size);
    return mapping_valid;
}

// Allocates size bytes of the user address space at a multiple of alignment, where 0 is any page,
// and maps them to the guest
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment) {
    return alloc_first_fit(state, user_main_memory_start, 0 - user_main_memory_start, size, alignment, name);
}

Address alloc_first_fit(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name) {
    const Address addr = allocate(state, base, range_size, size, alignment, name);
    if (addr)
        map_to_guest(state, addr, size, MemPerm::ReadWrite);
    return addr;
}

Address alloc_aligned(MemState &state, uint32_t size, std::string_view name, uint32_t alignment, Address start_addr) {
    const Address start = std::max(start_addr, GUEST_PAGE_SIZE);
    return alloc_first_fit(state, start, 0 - start, size, alignment, name);
}

Block alloc_block(MemState &state, uint32_t size, std::string_view name, Address start_addr) {
    const Address address = alloc_aligned(state, size, name, 0, start_addr);
    if (!address)
        return {};
    return Block(address, [&state](Address base) { deallocate(state, base); });
}

Address try_alloc_at(MemState &state, Address address, uint32_t size, std::string_view name) {
    const Address allocated = allocate_at(state, address, size, name);
    if (allocated)
        map_to_guest(state, address, size, MemPerm::ReadWrite);
    return allocated;
}

Address alloc_at(MemState &state, Address address, uint32_t size, std::string_view name) {
    const Address allocated = try_alloc_at(state, address, size, name);
    LOG_CRITICAL_IF(!allocated, "Failed to allocate at specific page. Memory address:{}, size:{}, name:{}",
        log_hex(address), log_hex(size), name);
    return allocated;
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

void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    // The host keeps a page the guest may only read writable, for the HLE code that fills it
    set_guest_perm(state, first, count, perm);
    // Give the host pages that hold them their access back. The ones a protection covers get the
    // protection's access and the rest open, which keeps the ones with only unmapped pages closed.
    // The tree runs from the highest address down, and its segments don't overlap.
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

void unmap_from_guest(MemState &state, Address address, uint32_t size) {
    std::unique_lock generation_lock(state.generation_mutex);
    const uint64_t end = uint64_t(address) + size;
    state.pins_changed.wait(generation_lock, [&] {
        for (const auto &[_, ranges] : state.pinned_ranges) {
            for (const auto &range : ranges) {
                if (range.size && uint64_t(range.address) < end && uint64_t(range.address) + range.size > address)
                    return false;
            }
        }
        return true;
    });
    const std::lock_guard lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    set_guest_perm(state, first, count, MemPerm::None);
    close_host_pages(state, address, size);
}

void deallocate(MemState &state, Address address) {
    std::unique_lock generation_lock(state.generation_mutex);
    const uint32_t page_num = address / GUEST_PAGE_SIZE;
    uint32_t page_count;
    {
        const std::lock_guard lock(state.mutex);
        if (!state.alloc_table || !state.alloc_table[page_num].allocated) {
            LOG_CRITICAL("Freeing unallocated page at {}", log_hex(address));
            return;
        }
        page_count = state.alloc_table[page_num].size;
    }
    const uint64_t allocation_start = uint64_t(page_num) * STANDARD_PAGE_SIZE;
    const uint64_t allocation_end = allocation_start + uint64_t(page_count) * STANDARD_PAGE_SIZE;
    state.pins_changed.wait(generation_lock, [&] {
        for (const auto &[_, ranges] : state.pinned_ranges) {
            for (const GuestMemoryRange &range : ranges) {
                const uint64_t end = uint64_t(range.address) + range.size;
                if (range.size && range.address < allocation_end && end > allocation_start)
                    return false;
            }
        }
        return true;
    });
    const std::lock_guard lock(state.mutex);
    AllocMemPage &page = state.alloc_table[page_num];
    if (!page.allocated || page.size != page_count) {
        LOG_CRITICAL("Allocation at {} changed while waiting for pinned memory", log_hex(address));
        return;
    }
    std::erase_if(state.guest_mspaces, [&](const auto &entry) {
        const auto &heap = entry.second;
        return uint64_t(heap.base) < allocation_end && uint64_t(heap.base) + heap.size > allocation_start;
    });
    std::erase_if(state.retired_guest_mspaces, [&](const auto &entry) {
        const auto &heap = entry.second;
        return uint64_t(heap.address) < allocation_end && uint64_t(heap.address) + heap.size > allocation_start;
    });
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

void unmap(MemState &state, Address address, uint32_t size) {
    unmap_from_guest(state, address, size);
}

void free(MemState &state, Address address) {
    deallocate(state, address);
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
    // Guest and renderer threads must stop using this state before memory is released.
    unregister_fault_memory(state);
    {
        const std::lock_guard lock(state.secondary_import_warning_mutex);
        state.secondary_import_warning_counts.clear();
    }
    const std::scoped_lock lock(state.generation_mutex, state.mutex);

    assert(state.pinned_ranges.empty());
    assert(state.retiring_external_ranges.empty());
    state.guest_mspaces.clear();
    state.retired_guest_mspaces.clear();

    state.protect_tree.clear();

    state.memory.reset();
    state.alloc_table.reset();
    state.allocator.reset();
    state.pages.reset();
    state.page_name_map.clear();
    state.page_table.reset();
    state.external_mapping.clear();
    state.writable_alias_mapping_count.store(0, std::memory_order_release);
    auto new_aliases = std::make_shared<WritableMemoryAliases>();
    new_aliases->generation.store(state.writable_aliases->generation.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    state.writable_aliases = std::move(new_aliases);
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

    if (pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !is_executing) {
        if (dispatch_access_violation(ptr, is_writing)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static bool install_access_violation_handler() {
    if (!AddVectoredExceptionHandler(1, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
        return false;
    }
    return true;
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

    if (!is_executing) {
        if (dispatch_access_violation(reinterpret_cast<uint8_t *>(info->si_addr), is_writing)) {
            return;
        }
    }

    LOG_CRITICAL("Unhandled access to 0x{:X}", reinterpret_cast<uintptr_t>(info->si_addr));
    raise(SIGTRAP);
    return;
}

static bool install_access_violation_handler() {
    struct sigaction sa;
    struct sigaction previous_segv;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = signal_handler;
    if (sigaction(SIGSEGV, &sa, &previous_segv) == -1) {
        LOG_CRITICAL("Failed to register an exception handler");
        return false;
    }
#ifdef __APPLE__
    // When accessing memory region which is PROT_NONE on macOS, it is raising SIGBUS not SIGSEGV.
    // So apply same signal handler to SIGBUS
    if (sigaction(SIGBUS, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler to SIGBUS");
        if (sigaction(SIGSEGV, &previous_segv, nullptr) == -1)
            LOG_CRITICAL("Failed to restore the previous SIGSEGV handler");
        return false;
    }
#endif
    return true;
}

#endif

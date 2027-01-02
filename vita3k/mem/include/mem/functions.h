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

#include <mem/block.h>
#include <mem/util.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

struct MemState;

// An allocation, with the name it was made with when names are kept
struct MemAllocation {
    Address address = 0;
    uint32_t size = 0;
    std::string name;
};

struct GuestMemoryRange {
    Address address;
    uint32_t size;
};

constexpr Address user_main_memory_start = 0x80000000U;
// The size of a guest page
constexpr uint32_t GUEST_PAGE_SIZE = KiB(4);
constexpr uint32_t STANDARD_PAGE_SIZE = GUEST_PAGE_SIZE;

// Permission when protecting a memory range
// Note: WriteOnly is actually not supported (ReadWrite used instead)
enum struct MemPerm {
    None = 0,
    ReadOnly = 1 << 0,
    WriteOnly = 1 << 1,
    ReadWrite = ReadOnly | WriteOnly
};

bool init(MemState &state, const bool use_page_table);
void deinit_mem(MemState &state);
// Allocates size bytes of the user address space at a multiple of alignment, where 0 is any page,
// and maps them to the guest. Returns 0 when they don't fit and for a size of 0.
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment = 0);
Address alloc_aligned(MemState &state, uint32_t size, std::string_view name, uint32_t alignment, Address start_addr = user_main_memory_start);
bool add_protect(MemState &state, Address addr, uint32_t size, MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve = {}, bool cache_invalidation = false);
inline bool add_protect(MemState &state, Address addr, uint32_t size, MemPerm perm, const ProtectCallback &callback, bool cache_invalidation) {
    return add_protect(state, addr, size, perm, callback, {}, cache_invalidation);
}
// Ends the protections of the host pages that hold the size bytes at addr without running their
// callbacks. The parts of them outside those pages stay.
void remove_protect(MemState &state, Address addr, uint32_t size);
bool add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr);
bool map_external_memory(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr, std::shared_ptr<void> lifetime = {}, bool may_have_writable_aliases = false, bool prevent_overlays = false, bool copy_on_write = false);
bool remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size);
std::shared_ptr<void> register_writable_memory_alias(MemState &mem, Address addr, uint32_t size);
uint64_t writable_memory_alias_generation(MemState &mem);
bool has_writable_memory_alias(MemState &mem, Address addr, uint32_t size);
// Whether a protection holds the page at addr
bool is_protecting(MemState &state, Address addr, MemPerm *perm = nullptr);
// Whether that protection also stops reads
bool is_protecting_reads(MemState &state, Address addr);
// The pages from begin to end, and all of the protections an access there can end
std::pair<Address, Address> get_protected_range(MemState &state, Address begin, Address end);
bool is_valid_addr(const MemState &state, Address addr);
bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len);
// Whether the guest may write all of the len bytes at addr
bool is_writable_addr_len(const MemState &state, Address addr, uint32_t len);
// The bytes from addr, at most size, that are one run of host memory, so one host pointer covers them
uint32_t host_run_len(const MemState &state, Address addr, uint32_t size);
// Copies size guest bytes to dst, false and nothing copied when any of them isn't mapped
bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size);
// Copies size bytes to the guest up to the first page it may not write, false when it stops there
bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size);
// Copies a guest string up to its terminator or max bytes like sceKernelStrncpyFromUser. dst holds max
// bytes, and the bytes after the terminator are copied too up to the end of its page. Gives the length
// of the copy, max when no terminator is in it, -1 at an unmapped page.
int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max);
// Copies like copy_from_guest for a thread that isn't the guest's, like a debugger. Nothing frees or
// unmaps the pages meanwhile, and the copy takes no fault.
bool read_guest(MemState &state, void *dst, Address src, uint32_t size);
// Copies like copy_to_guest for a thread that isn't the guest's. It also writes the pages the guest may
// only read, like a debugger does.
bool write_guest(MemState &state, Address dst, const void *src, uint32_t size);
uint64_t pin_guest_memory(MemState &state, std::span<const GuestMemoryRange> ranges);
void unpin_guest_memory(MemState &state, uint64_t pin);
bool prepare_guest_memory_write(MemState &state, Address destination, uint32_t size);
// Writes selected ranges from a source laid out like the pinned destination range. Resolves host protections before writing.
bool write_pinned_guest_memory_ranges(MemState &state, GuestMemoryRange destination, const uint8_t *source, std::span<const GuestMemoryRange> ranges);
bool read_guest_memory(MemState &state, Address source, void *destination, uint32_t size);
bool compare_guest_memory(MemState &state, Address left, Address right, uint32_t size, bool stop_at_null, int &result);
bool write_guest_memory(MemState &state, Address destination, const void *source, uint32_t size);
bool write_guest_memory_with_cache_invalidation(MemState &state, Address destination, const void *source, uint32_t size);
bool write_guest_memory_padded(MemState &state, Address destination, const void *source, uint32_t source_size, uint32_t total_size);
bool copy_guest_memory(MemState &state, Address destination, Address source, uint32_t size);
bool move_guest_memory(MemState &state, Address destination, Address source, uint32_t size);
bool fill_guest_memory(MemState &state, Address destination, uint8_t value, uint32_t size);
enum class GuestMspaceOp { create,
    destroy,
    is_empty,
    malloc,
    calloc,
    memalign,
    realloc,
    free };
enum class GuestMspaceStatus { success,
    invalid,
    exhausted };
struct GuestMspaceStats {
    uint32_t capacity;
    uint32_t footprint;
    uint32_t peak_in_use;
    uint32_t current_in_use;
};
GuestMspaceStatus guest_mspace_op(MemState &state, GuestMspaceOp op, Address space, Address ptr,
    uint32_t size, uint32_t extra, Address &result);
bool guest_mspace_destroy_many(MemState &state, std::span<const Address> spaces);
bool guest_mspace_stats(MemState &state, Address space, GuestMspaceStats &stats);
// Ends the protection of a host address before an OS write that takes no fault.
void notify_write_access(uint8_t *address) noexcept;
// Allocates size bytes at the lowest address in the range_size bytes from base where they are free
// that is a multiple of alignment, a power of two, and of a page, or returns 0. They hold zeros and
// are not mapped to the guest.
Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name);
// Allocates size bytes at address, or returns 0 when any of their pages is taken
Address allocate_at(MemState &state, Address address, uint32_t size, std::string_view name);
// allocate_at with the state's mutex held
Address allocate_at_locked(MemState &state, Address address, uint32_t size, std::string_view name);
// The lowest run of free pages in [base, end), as its address and size, with a size of 0 when there is
// none, with the state's mutex held. base is a multiple of a page, and the page of end's last byte is in.
std::pair<Address, uint32_t> free_range_locked(const MemState &state, Address base, Address end);
// Gives back the allocation at address
void deallocate(MemState &state, Address address);
// Maps the pages of the size bytes at address, which an allocation holds, to the guest with what it
// may do with them. The protections of them hold again.
void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm);
// Takes the pages of the size bytes at address away from the guest. They read as unmapped and keep
// their contents, and no protection that starts or ends meanwhile gives the host access to them. A
// protection of them stays.
void unmap_from_guest(MemState &state, Address address, uint32_t size);
Block alloc_block(MemState &mem, uint32_t size, std::string_view name, Address start_addr = user_main_memory_start);
Address alloc_at(MemState &state, Address address, uint32_t size, std::string_view name);
Address try_alloc_at(MemState &state, Address address, uint32_t size, std::string_view name);
// Allocates and maps size bytes at the first fitting address in the range, or returns 0.
Address alloc_first_fit(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name);
// Makes the size bytes at address, which an allocation holds, read as unmapped until it is freed
void unmap(MemState &state, Address address, uint32_t size);
void free(MemState &state, Address address);
// The bytes no allocation holds
uint32_t mem_available(MemState &state);
// Gives the first allocation at or above from, false when there is none
bool next_allocation(MemState &state, Address from, MemAllocation &allocation);

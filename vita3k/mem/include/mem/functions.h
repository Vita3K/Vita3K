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

#include <mem/util.h>

#include <functional>
#include <string>

struct MemState;

// An allocation, with the name it was made with when names are kept
struct MemAllocation {
    Address address = 0;
    uint32_t size = 0;
    std::string name;
};

using AccessViolationHandler = std::function<bool(uint8_t *addr, bool write)>;

constexpr Address user_main_memory_start = 0x80000000U;
// The size of a guest page
constexpr uint32_t STANDARD_PAGE_SIZE = KiB(4);

// Permission when protecting a memory range
// Note: WriteOnly is actually not supported (ReadWrite used instead)
enum struct MemPerm {
    None = 0,
    ReadOnly = 1 << 0,
    WriteOnly = 1 << 1,
    ReadWrite = ReadOnly | WriteOnly
};

constexpr MemPerm most_restrictive_perm(MemPerm a, MemPerm b) {
    if (a == MemPerm::None || b == MemPerm::None)
        return MemPerm::None;
    if (a == MemPerm::ReadOnly || b == MemPerm::ReadOnly)
        return MemPerm::ReadOnly;
    if (a == MemPerm::WriteOnly || b == MemPerm::WriteOnly)
        return MemPerm::WriteOnly;
    return MemPerm::ReadWrite;
}

bool init(MemState &state, const bool use_page_table);
void deinit_mem(MemState &state);
Address alloc(MemState &state, uint32_t size, const char *name, Address start_addr = user_main_memory_start);
Address alloc_aligned(MemState &state, uint32_t size, const char *name, unsigned int alignment, Address start_addr = user_main_memory_start);
bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve = {});
// Ends the protections of the host pages that hold the size bytes at addr without running their
// callbacks. The parts of them outside those pages stay.
void remove_protect(MemState &state, Address addr, uint32_t size);
void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr);
void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size);
bool is_protecting(MemState &state, Address addr, MemPerm *perm = nullptr);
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
// Copies a guest string up to its terminator or max bytes like sceKernelStrncpyFromUser.
// Gives the length of the copy, max when no terminator is in it, -1 at an unmapped page.
int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max);
// Copies like copy_from_guest for a thread that isn't the guest's, like a debugger. Nothing frees or
// unmaps the pages meanwhile, and the copy takes no fault.
bool read_guest(MemState &state, void *dst, Address src, uint32_t size);
// Copies like copy_to_guest for a thread that isn't the guest's. It also writes the pages the guest may
// only read, like a debugger does.
bool write_guest(MemState &state, Address dst, const void *src, uint32_t size);
bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept;
void notify_write_access(uint8_t *address) noexcept;
// The lowest address in the range_size bytes from base of size free bytes that is a multiple of
// alignment, a power of two, and of a page, or 0
Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment);
// Allocates size bytes at the address find_free gives, or returns 0. They hold zeros and are not
// mapped to the guest.
Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, const char *name);
// Allocates size bytes at address, or returns 0 when any of their pages is taken
Address allocate_at(MemState &state, Address address, uint32_t size, const char *name);
// Gives back the allocation at address
void deallocate(MemState &state, Address address);
// Maps the pages of the size bytes at address, which an allocation holds, to the guest with what it
// may do with them. The protections of them hold again.
void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm);
// Takes the pages of the size bytes at address away from the guest. They read as unmapped and keep
// their contents, and no protection that starts or ends meanwhile gives the host access to them. A
// protection of them stays.
void unmap_from_guest(MemState &state, Address address, uint32_t size);
// The bytes no allocation holds
uint32_t mem_available(MemState &state);
// Gives the first allocation at or above from, false when there is none
bool next_allocation(MemState &state, Address from, MemAllocation &allocation);

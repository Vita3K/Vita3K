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

#include <kernel/kernel_object.h>
#include <kernel/types.h>

#include <mem/util.h>

#include <array>
#include <map>
#include <mutex>
#include <optional>

struct KernelState;

// Fields of a memory block type code
// Set for a kernel type
constexpr SceUInt32 MEMBLOCK_TYPE_KERNEL_MASK = 0xF0000000;
// The partition index, which picks the user address range
constexpr SceUInt32 MEMBLOCK_TYPE_PARTITION_INDEX_MASK = 0x0F000000;
// The ScePhyMemPart its physical memory comes from
constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_MASK = 0x00F00000;
// The memory attributes of its pages, from the ARM TEX, C and B bits, which the info calls report the
// SCE_KERNEL_MEMORY_TYPE_NORMAL bits of as the memory type
constexpr SceUInt32 MEMBLOCK_TYPE_MEMORY_ATTR_MASK = 0x0000FF00;
constexpr SceUInt32 MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT = 8;
// What an app may do with it, which the info calls report as the access
constexpr SceUInt32 MEMBLOCK_TYPE_USER_ACCESS_MASK = 0x000000F0;
constexpr SceUInt32 MEMBLOCK_TYPE_USER_ACCESS_SHIFT = 4;

// The access bits of a block, which the info calls report without execute
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_R = 0x04;
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_W = 0x02;
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_X = 0x01;

constexpr SceUInt32 MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDRAM = 0x09000000;
constexpr SceUInt32 MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG = 0x0E000000;
constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_CDRAM = 0x00400000;
constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_PHYCONT = 0x00800000;
constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_CDIALOG = 0x00A00000;
constexpr SceUInt32 MEMBLOCK_TYPE_MEMORY_ATTR_NORMAL_NC = 0x00008000;

// The smallest alignment of a block, of a CDRAM one and of a physically contiguous one. The size of
// an app's block is a multiple of it too.
constexpr SceSize MEMBLOCK_MIN_ALIGNMENT = KiB(4);
constexpr SceSize MEMBLOCK_CDRAM_MIN_ALIGNMENT = KiB(256);
constexpr SceSize MEMBLOCK_PHYCONT_MIN_ALIGNMENT = MiB(1);

// Attributes of a memory block type
// The find and info calls show its blocks to an app
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_VISIBLE = 0x00000001;
// Only with the tool DIP switch
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_TOOL_ONLY = 0x00000020;
// CDRAM, in 256 KiB units
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_CDRAM = 0x00000080;
// Whole MiB sections
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_SECTION = 0x00080000;

// A row of the memory block type table
struct MemBlockTypeInfo {
    SceKernelMemBlockType type;
    SceUInt32 code;
    SceUInt32 attr;
    // The biggest alignment a block of the type may ask for
    SceSize max_alignment;
};

// Returns the row of type, or null
const MemBlockTypeInfo *find_type_info(SceKernelMemBlockType type);
// Returns whether the find and info calls show blocks of the type to an app
bool is_visible_type(SceKernelMemBlockType type);

// Checks of an app's block, which return 0 or the error. The type check gives the type's row.
SceInt32 check_user_type(SceKernelMemBlockType type, const MemBlockTypeInfo *&info);
SceInt32 check_user_size(const MemBlockTypeInfo &info, SceSize size);
SceInt32 check_user_alignment(const MemBlockTypeInfo &info, SceSize alignment);

// Where an app's blocks go, by user region
constexpr Address USER_CDRAM_BASE = 0x60000000;
constexpr Address USER_CDIALOG_UNCACHED_BASE = 0x68000000;
constexpr Address USER_UNCACHED_BASE = 0x70000000;
constexpr Address USER_MAIN_BASE = 0x80000000;
constexpr Address USER_CDIALOG_BASE = 0xD0000000;

// The physical memory a block's pages come from
enum class PhyMemPart {
    Game,
    PhyCont,
    GameCdram,
    GameCDialog,
    Count,
};

// Where blocks of a type go
struct MemBlockKind {
    // The address the search for a free range starts at
    Address start;
    // The physical memory the pages come from
    PhyMemPart part;
    // The smallest alignment
    SceSize unit;
};

// Returns where blocks of the type go
MemBlockKind kind_of(SceKernelMemBlockType type);

// The memory types the info calls report
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL_NC = 0x80;
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL = 0xD0;

// A memory block that guest code refers to by UID
class MemBlock final : public WithClass<MemBlock, DLink> {
public:
    MemBlock(const char *name, SceKernelMemBlockType type, Address vbase, SceSize size)
        : WithClass(name)
        , type(type)
        , vbase(vbase)
        , size(size) {}

    // Returns what the info calls report.
    SceKernelMemBlockInfo info() const;

    const SceKernelMemBlockType type;
    const Address vbase;
    const SceSize size;
};

using MemBlockRef = Ref<MemBlock>;

struct SysmemState {
    std::mutex mutex;
    // The blocks that own their pages, by base address
    std::map<Address, MemBlockRef> blocks;

    // The bytes the blocks take from each physical part
    std::array<SceSize, static_cast<size_t>(PhyMemPart::Count)> part_used{};

    // The blocks for code. Only sceKernelFreeMemBlockForVM takes one out and gives its space back.
    std::map<SceUID, SceKernelVARange> vm_blocks;
    // The address space they take, of the 16 MiB they share
    SceSize vm_space_used = 0;
    bool vm_domain_open = false;

    // Returns the block that holds addr, or null.
    MemBlockRef find_containing(Address addr) const {
        const auto it = blocks.upper_bound(addr);
        if (it == blocks.begin())
            return nullptr;
        const MemBlockRef &block = std::prev(it)->second;
        return addr - block->vbase < block->size ? block : nullptr;
    }

    // Returns the block at addr of exactly size bytes, or null.
    MemBlockRef find_exact(Address addr, SceSize size) const {
        const auto it = blocks.find(addr);
        if (it == blocks.end() || it->second->size != size)
            return nullptr;
        return it->second;
    }
};

// Adds size, negative for a freed block, to the bytes taken from the physical part of a block of the
// type, with the state's mutex held
void count_block(SysmemState &state, SceKernelMemBlockType type, SceSSize size);
// Adds a block of the type at base to the blocks and the kernel objects and counts it in its
// partition's free size, with the state's mutex held. Returns its UID.
SceUID add_block(KernelState &kernel, SysmemState &state, const char *name, SceKernelMemBlockType type, Address base, SceSize size);
// Finds the block with this UID. Returns 0, INVALID_UID, or INVALID_UID_CLASS for another class or a thread.
SceInt32 find_block(KernelState &kernel, SceUID uid, MemBlockRef &block);

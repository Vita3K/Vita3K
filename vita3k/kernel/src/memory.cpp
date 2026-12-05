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

#include <kernel/memory.h>

#include <kernel/state.h>
#include <mem/functions.h>
#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <bit>

// A range of user addresses that blocks of some types are placed in
struct Partition {
    Address base;
    SceSize size;
};

// The user partitions, with the game's part of CDRAM
constexpr Partition USER_CDRAM_PARTITION = { 0x61000000, 0x07000000 };
constexpr Partition USER_CDIALOG_NC_PARTITION = { 0x68000000, 0x08000000 };
constexpr Partition USER_UNCACHE_PARTITION = { 0x70000000, 0x10000000 };
constexpr Partition USER_IO_PARTITION = { 0x80000000, 0x01000000 };
constexpr Partition USER_MAIN_PARTITION = { 0x81000000, 0x4F000000 };
constexpr Partition USER_CDIALOG_PARTITION = { 0xD0000000, 0x10000000 };
// Vita3K's kernel partition, below the game kernel partitions at 0x18000000
constexpr Partition KERNEL_PARTITION = { 0x10000000, 0x08000000 };

// Where blocks of a type go and which part their pages come from
struct MemBlockKind {
    SceKernelMemBlockType type;
    Partition partition;
    PhyMemPart part;
};

constexpr MemBlockKind KINDS[] = {
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_L1WBWA_RW, USER_CDRAM_PARTITION, PhyMemPart::GameCdram },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R, USER_CDRAM_PARTITION, PhyMemPart::GameCdram },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, USER_CDRAM_PARTITION, PhyMemPart::GameCdram },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_DEVICE_RW, USER_IO_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R, USER_MAIN_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, USER_MAIN_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, USER_MAIN_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, USER_UNCACHE_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_GAME_RW, USER_MAIN_PARTITION, PhyMemPart::Game },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, USER_MAIN_PARTITION, PhyMemPart::PhyCont },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, USER_UNCACHE_PARTITION, PhyMemPart::PhyCont },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_RW, USER_MAIN_PARTITION, PhyMemPart::GameCDialog },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_NC_RW, USER_UNCACHE_PARTITION, PhyMemPart::GameCDialog },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE, USER_CDIALOG_NC_PARTITION, PhyMemPart::GameCDialog },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE, USER_CDIALOG_NC_PARTITION, PhyMemPart::GameCDialog },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO, USER_CDIALOG_PARTITION, PhyMemPart::GameCDialog },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW, USER_CDIALOG_PARTITION, PhyMemPart::GameCDialog },
};

// Returns where blocks of the type go. A type with bits in its top nibble is a kernel type.
static MemBlockKind kind_of(SceKernelMemBlockType type) {
    if (type >> 28)
        return { type, KERNEL_PARTITION, PhyMemPart::Kernel };
    const auto kind = std::ranges::find(KINDS, type, &MemBlockKind::type);
    return kind != std::end(KINDS) ? *kind : MemBlockKind{ type, USER_MAIN_PARTITION, PhyMemPart::Game };
}

PhyMemPart phymem_part_of(SceKernelMemBlockType type) {
    return kind_of(type).part;
}

// Returns the bytes a block takes from its part. A PHYCONT block takes a power of two below 1 MiB
// and whole MiB from there.
static uint64_t charge_of(SceSize size, bool phycont) {
    if (!phycont)
        return size;
    return size < MiB(1) ? std::bit_ceil(size) : align(static_cast<uint64_t>(size), MiB(1));
}

// Returns the base alignment of a block. CDRAM only takes its granule or the asked alignment.
static SceSize placement_alignment(PhyMemPart part, SceSize size, SceSize asked) {
    if (part == PhyMemPart::GameCdram)
        return std::max(asked, MEMBLOCK_CDRAM_MIN_ALIGNMENT);
    const SceSize alignment = std::max({ std::min<SceSize>(std::bit_floor(size), MiB(1)), asked, MEMBLOCK_MIN_ALIGNMENT });
    return std::min<SceSize>(alignment, MiB(16));
}

SceKernelMemBlockInfo MemBlock::info() const {
    SceKernelMemBlockInfo info{};
    info.size = sizeof(info);
    info.mappedBase = Ptr<void>(vbase + extra_low);
    info.mappedSize = size - extra_low;
    // The normal memory type bits of the memory attributes, and an app's read and write access
    info.memoryType = ((type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) >> MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT) & SCE_KERNEL_MEMORY_TYPE_NORMAL;
    info.access = ((type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT) & (SCE_KERNEL_MEMORY_ACCESS_R | SCE_KERNEL_MEMORY_ACCESS_W);
    info.type = type;
    return info;
}

// Adds the block to the blocks and takes its pages from its part
static void insert_block(SysmemState &state, const MemBlockRef &block) {
    state.blocks.emplace(block->vbase, block);
    state.part_used[static_cast<size_t>(block->part)] += charge_of(block->size - block->extra_low, block->phycont);
}

SceUID add_block(KernelState &kernel, SysmemState &state, const MemBlockRef &block) {
    insert_block(state, block);
    return kernel.objects.add(block, kernel.get_next_uid());
}

// Returns the lowest address in the partition of size free bytes at the alignment. The page map
// sees the start of a block that has no pages as free, so the blocks are checked too.
static Address find_place(const MemState &mem, const SysmemState &state, const Partition &partition, SceSize size, SceSize alignment) {
    const Address end = partition.base + partition.size;
    Address start = partition.base;
    while (const Address base = find_free(mem, start, end, size, alignment)) {
        // The last block that starts below the end of the range is the only one that can overlap it
        const auto next = state.blocks.lower_bound(base + size);
        if (next == state.blocks.begin())
            return base;
        const MemBlock &below = *std::prev(next)->second;
        const uint64_t below_end = uint64_t(below.vbase) + below.size;
        if (below_end <= base)
            return base;
        const uint64_t next_start = partition.base + align(below_end - partition.base, uint64_t(alignment));
        if (next_start >= end)
            return 0;
        start = static_cast<Address>(next_start);
    }
    return 0;
}

SceInt32 alloc_block(MemState &mem, SysmemState &state, const char *name, SceKernelMemBlockType type, SceSize size, const SceKernelAllocMemBlockOptKernel *opt, MemBlockRef &block) {
    if (!name || !size)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    SceSize asked_alignment = 0;
    Address vbase = 0;
    bool phycont = false;
    SceSize extra_low = 0;
    if (opt) {
        constexpr SceUInt32 IMPLEMENTED_ATTRS = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT;
        if (const SceUInt32 ignored = opt->attr & ~IMPLEMENTED_ATTRS)
            LOG_WARN("ksceKernelAllocMemBlock: ignoring attributes {} of block {}", log_hex(ignored), name);
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE)
            vbase = opt->vbase.address();
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT) {
            if (opt->alignment & (opt->alignment - 1))
                return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
            asked_alignment = opt->alignment;
        }
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW) {
            if (opt->extraLow % MEMBLOCK_MIN_ALIGNMENT || opt->extraLow == 0 || opt->extraLow >= MiB(16) || opt->extraLow >= size)
                return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
            extra_low = opt->extraLow;
        }
        phycont = opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT;
    }

    const MemBlockKind kind = kind_of(type);
    const Partition &partition = kind.partition;
    const SceSize alignment = placement_alignment(kind.part, size, asked_alignment);
    const SceInt32 part_error = kind.part == PhyMemPart::GameCdram ? SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM : SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE;

    // CDRAM takes its pages before its address, the other parts place the address first. Only the
    // part after extra_low gets pages.
    const bool out_of_pages = charge_of(size - extra_low, phycont) > state.part_free(kind.part);
    if (out_of_pages && kind.part == PhyMemPart::GameCdram)
        return part_error;

    if (vbase) {
        // A fixed range starts on a page and lies in the free space of the type's partition, where
        // the pages and the blocks without pages below their extra_low are taken
        if (vbase % MEMBLOCK_MIN_ALIGNMENT)
            return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
        if (vbase < partition.base || size > partition.size || vbase - partition.base > partition.size - size)
            return SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS;
        const auto next = state.blocks.lower_bound(vbase + size);
        const bool overlaps = next != state.blocks.begin() && uint64_t(std::prev(next)->second->vbase) + std::prev(next)->second->size > vbase;
        if (overlaps || find_free(mem, vbase, vbase + size, size, 0) != vbase)
            return SCE_KERNEL_ERROR_PARTITION_ERROR;
        if (out_of_pages)
            return part_error;
    } else if (out_of_pages) {
        // A size whose aligned end wraps passes the 32-bit fit test, so its pages run out
        const bool wraps = static_cast<SceSize>(size + alignment - 1) < size;
        if (wraps || find_free(mem, partition.base, partition.base + partition.size, size, alignment))
            return part_error;
    }

    // A CDRAM block whose pages no free range holds has run out of pages like a full part
    const Address base = vbase ? vbase : find_place(mem, state, partition, size, alignment);
    if (!base)
        return kind.part == PhyMemPart::GameCdram ? part_error : SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS;
    if (!try_alloc_at(mem, base + extra_low, size - extra_low, name))
        return vbase ? SCE_KERNEL_ERROR_PARTITION_ERROR : SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS;

    block = MemBlockRef::make(name, type, base, size, kind.part, phycont, extra_low);
    insert_block(state, block);
    return SCE_KERNEL_OK;
}

void free_block(MemState &mem, SysmemState &state, const MemBlockRef &block) {
    state.blocks.erase(block->vbase);
    free(mem, block->vbase + block->extra_low);
    state.part_used[static_cast<size_t>(block->part)] -= charge_of(block->size - block->extra_low, block->phycont);
}

SceInt32 alloc_kernel_block(KernelState &kernel, MemState &mem, const char *name, SceKernelMemBlockType type, SceSize size, const SceKernelAllocMemBlockOptKernel *opt, MemBlockRef &block) {
    SysmemState &state = *kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state.mutex);
    if (const SceInt32 error = alloc_block(mem, state, name, type, size, opt, block))
        return error;
    kernel.kernel_objects.add(block, kernel.get_next_uid());
    return SCE_KERNEL_OK;
}

void free_kernel_block(KernelState &kernel, MemState &mem, const MemBlockRef &block) {
    SysmemState &state = *kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state.mutex);
    kernel.kernel_objects.remove<MemBlock>(block->uid, 0);
    free_block(mem, state, block);
}

SceInt32 find_block(KernelState &kernel, SceUID uid, MemBlockRef &block) {
    block = kernel.objects.find<MemBlock>(uid);
    if (block)
        return 0;
    if (kernel.objects.find(uid))
        return SCE_KERNEL_ERROR_INVALID_UID_CLASS;
    return SCE_KERNEL_ERROR_INVALID_UID;
}

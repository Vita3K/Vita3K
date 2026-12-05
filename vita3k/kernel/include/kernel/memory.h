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

#include <array>
#include <map>
#include <mutex>
#include <optional>

struct KernelState;
struct MemState;

struct SceKernelAllocMemBlockOptKernel {
    SceSize size;
    SceUInt32 unk_4;
    SceUInt32 attr;
    // The address to map the block at
    Ptr<void> vbase;
    // The physical address to use as its base
    SceUInt32 pbase;
    SceSize alignment;
    // The sizes of the extra areas from vbase and after the block
    SceSize extraLow;
    SceSize extraHigh;
    // The block this one is based on
    SceUID baseMemBlock;
    SceUID pid;
    // A SceKernelPAVector
    Ptr<void> pPAV;
    // What the block's size is rounded up to
    SceSize roundupUnitSize;
    SceUInt8 domain;
    // Related to SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20
    SceUInt32 unk_34[9];
};
static_assert(sizeof(SceKernelAllocMemBlockOptKernel) == 0x58);

// Attributes of an allocation, most of which enable a member of its option
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE = 0x00000001;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PBASE = 0x00000002;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT = 0x00000004;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW = 0x00000008;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_HIGH = 0x00000010;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20 = 0x00000020;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_BASE = 0x00000040;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PID = 0x00000080;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_BASENAME = 0x00000200;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PPAV = 0x00001000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ROUNDUP = 0x00002000;
// sceKernelOpenMemBlock may open the block
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN = 0x00004000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_DOMAIN = 0x00010000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_NOPHYPAGE = 0x00020000;
// Don't map the block
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_DONT_MAP = 0x00040000;
// The block is physically contiguous
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT = 0x00200000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_UNK = 0x00400000;
// The block shares its base block's address or physical pages, with HAS_BASE
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_VBASE = 0x00800000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_PHYPAGE = 0x01000000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ALLOW_PARTIAL_OP = 0x04000000;

// Fields of a memory block type code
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

constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_CDRAM = 0x00400000;
constexpr SceUInt32 MEMBLOCK_TYPE_PHYMEMPART_PHYCONT = 0x00800000;

// The memory types the info calls report
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL_NC = 0x80;
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL = 0xD0;

// The smallest alignment of a block, of a CDRAM one and of a physically contiguous one. The size of
// an app's block is a multiple of it too.
constexpr SceSize MEMBLOCK_MIN_ALIGNMENT = KiB(4);
constexpr SceSize MEMBLOCK_CDRAM_MIN_ALIGNMENT = KiB(256);
constexpr SceSize MEMBLOCK_PHYCONT_MIN_ALIGNMENT = MiB(1);

// The physical memory parts that blocks take their pages from, the app's, the shell's and the
// kernel's
enum class PhyMemPart : uint8_t {
    Game,
    PhyCont,
    GameCdram,
    GameCDialog,
    Shell,
    // The kernel's own part, which Vita3K keeps no budget for
    Kernel,
    Count,
};

// Returns the part that blocks of the type take their pages from.
PhyMemPart phymem_part_of(SceKernelMemBlockType type);

// A memory block that guest code refers to by UID
class MemBlock final : public WithClass<MemBlock, DLink> {
public:
    MemBlock(const char *name, SceKernelMemBlockType type, Address vbase, SceSize size, PhyMemPart part, bool phycont = false, SceSize extra_low = 0)
        : WithClass(name)
        , type(type)
        , vbase(vbase)
        , size(size)
        , part(part)
        , phycont(phycont)
        , extra_low(extra_low) {}

    // Returns what the info calls report.
    SceKernelMemBlockInfo info() const;

    const SceKernelMemBlockType type;
    const Address vbase;
    const SceSize size;
    // The part its pages come from
    const PhyMemPart part;
    // Allocated with the PHYCONT attribute, so its pages are physically contiguous
    const bool phycont;
    // The bytes at the start of the block that have no pages, like the guard page below a stack
    const SceSize extra_low;
};

using MemBlockRef = Ref<MemBlock>;

struct SysmemState {
    std::mutex mutex;
    // The blocks that own their pages, by base address
    std::map<Address, MemBlockRef> blocks;

    // The size of each part, the game's from its param.sfo, and the shell's that its shared blocks
    // like the system fonts take
    std::array<SceSize, static_cast<size_t>(PhyMemPart::Count)> part_sizes{ MiB(256), MiB(26), MiB(112), MiB(9), MiB(50), UINT32_MAX };
    // The bytes the blocks take from each part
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

    // Returns the free bytes of the part.
    SceSize part_free(PhyMemPart part) const {
        const SceSize size = part_sizes[static_cast<size_t>(part)];
        const SceSize used = part_used[static_cast<size_t>(part)];
        return used < size ? size - used : 0;
    }
};

// Allocates a block like ksceKernelAllocMemBlock and adds it to the blocks, with the state's mutex
// held. Returns 0 and the block, or the error.
SceInt32 alloc_block(MemState &mem, SysmemState &state, const char *name, SceKernelMemBlockType type, SceSize size, const SceKernelAllocMemBlockOptKernel *opt, MemBlockRef &block);
// Adds the block to the blocks and the kernel objects and takes its pages from its part, with the
// state's mutex held. Returns its UID.
SceUID add_block(KernelState &kernel, SysmemState &state, const MemBlockRef &block);
// Takes the block out of the blocks and gives its pages back, with the state's mutex held.
void free_block(MemState &mem, SysmemState &state, const MemBlockRef &block);

// Allocates a block that the kernel owns, which no UID of the app reaches. Returns 0 and the block,
// or the error.
SceInt32 alloc_kernel_block(KernelState &kernel, MemState &mem, const char *name, SceKernelMemBlockType type, SceSize size, const SceKernelAllocMemBlockOptKernel *opt, MemBlockRef &block);
// Frees a block that the kernel owns. A pinned block keeps its pages and range.
void free_kernel_block(KernelState &kernel, MemState &mem, const MemBlockRef &block);
// Finds the block with this UID. Returns 0, INVALID_UID, or INVALID_UID_CLASS for another class or a thread.
SceInt32 find_block(KernelState &kernel, SceUID uid, MemBlockRef &block);

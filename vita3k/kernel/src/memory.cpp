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

#include <array>
#include <bit>

// The rows of the types an app may name, and of USER_RX for the blocks for code
static constexpr MemBlockTypeInfo TYPE_INFOS[] = {
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0x09C08060, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R, 0x09C08040, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_L1WBWA_RW, 0x09C04060, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_DEVICE_RW, 0x0BB00860, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 0x0DB08060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R, 0x0CB0D040, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, 0x0CB0D050, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x0CB0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, 0x0C80D060, 0x11080101, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_RW, 0x0CA0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_NC_RW, 0x0DA08060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_GAME_RW, 0x0C50D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_RW, 0x0CF0D060, 0x02500021, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_NC_RW, 0x0DF08060, 0x02500021, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 0x0D808060, 0x11080101, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO, 0x0EA0D040, 0x23100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW, 0x0EA0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE, 0x0FA08040, 0x23100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE, 0x0FA08060, 0x03100001, MiB(16) },
};

const MemBlockTypeInfo *find_type_info(SceKernelMemBlockType type) {
    for (const MemBlockTypeInfo &info : TYPE_INFOS)
        if (info.type == type)
            return &info;
    return nullptr;
}

SceSize unit_of(const MemBlockTypeInfo &info) {
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return MEMBLOCK_PHYCONT_MIN_ALIGNMENT;
    if (info.attr & MEMBLOCK_TYPE_ATTR_CDRAM)
        return MEMBLOCK_CDRAM_MIN_ALIGNMENT;
    return MEMBLOCK_MIN_ALIGNMENT;
}

bool is_visible_type(SceKernelMemBlockType type) {
    const MemBlockTypeInfo *info = find_type_info(type);
    return info && (info->attr & MEMBLOCK_TYPE_ATTR_VISIBLE);
}

SceInt32 check_user_type(SceKernelMemBlockType type, const MemBlockTypeInfo *&info) {
    info = find_type_info(type);
    // USER_RX blocks are only for code, which has its own call
    if (!info || type == SCE_KERNEL_MEMBLOCK_TYPE_USER_RX)
        return type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RX_UNCACHE ? SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE : SCE_KERNEL_ERROR_ILLEGAL_BLOCK_TYPE;
    return info->attr & MEMBLOCK_TYPE_ATTR_TOOL_ONLY ? SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE : 0;
}

SceInt32 check_user_size(const MemBlockTypeInfo &info, SceSize size) {
    if (size == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    if (size % unit_of(info) == 0)
        return 0;
    if (info.attr & MEMBLOCK_TYPE_ATTR_CDRAM)
        return SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM;
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    return SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_SIZE;
}

SceInt32 check_user_alignment(const MemBlockTypeInfo &info, SceSize alignment) {
    // 0 asks for no alignment, which every type takes
    if (alignment == 0)
        return 0;
    if (!std::has_single_bit(alignment))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    // A section takes only an alignment under a page
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return alignment >= MEMBLOCK_MIN_ALIGNMENT ? SCE_KERNEL_ERROR_INVALID_ARGUMENT : 0;
    if ((info.attr & MEMBLOCK_TYPE_ATTR_CDRAM) && alignment >= MEMBLOCK_MIN_ALIGNMENT && alignment < MEMBLOCK_CDRAM_MIN_ALIGNMENT)
        return SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM;
    return alignment > info.max_alignment ? SCE_KERNEL_ERROR_INVALID_ARGUMENT : 0;
}

// The index of a user partition in a code
enum UserPartitionIndex : SceUInt32 {
    SCE_KERNEL_USER_CDRAM = 9,
    SCE_KERNEL_USER_IO = 11,
    SCE_KERNEL_USER_MAIN = 12,
    SCE_KERNEL_USER_UNCACHE = 13,
    SCE_KERNEL_USER_CDIALOG = 14,
    SCE_KERNEL_USER_CDIALOG_NC = 15,
};

// The user partitions by their index, empty for those no block goes in
static constexpr auto USER_PARTITIONS = [] {
    std::array<MemPartition, 16> partitions{};
    partitions[SCE_KERNEL_USER_CDRAM] = { USER_CDRAM_BASE, MiB(128) };
    partitions[SCE_KERNEL_USER_IO] = { USER_IO_BASE, MiB(16) };
    partitions[SCE_KERNEL_USER_MAIN] = { USER_MAIN_BASE, USER_MAIN_SIZE };
    partitions[SCE_KERNEL_USER_UNCACHE] = { USER_UNCACHE_BASE, MiB(256) };
    partitions[SCE_KERNEL_USER_CDIALOG] = { USER_CDIALOG_BASE, MiB(256) };
    partitions[SCE_KERNEL_USER_CDIALOG_NC] = { USER_CDIALOG_NC_BASE, MiB(128) };
    return partitions;
}();

// The slot of a physical part in a code
enum PhyMemPartSlot : SceUInt32 {
    // ScePhyMemPartGame, for USER_MAIN_GAME_RW
    SCE_PHYMEMPART_GAME_RW = 5,
    SCE_PHYMEMPART_PHYCONT = 8,
    SCE_PHYMEMPART_GAME_CDIALOG = 10,
    SCE_PHYMEMPART_GAME = 11,
    SCE_PHYMEMPART_GAME_CDRAM = 12,
};

const MemPartition &partition_of(const MemBlockTypeInfo &info) {
    return USER_PARTITIONS[(info.code >> MEMBLOCK_CODE_PARTITION_INDEX_SHIFT) & 0xF];
}

PhyMemPart part_of(const MemBlockTypeInfo &info) {
    switch ((info.code >> MEMBLOCK_CODE_PHYMEMPART_SHIFT) & 0xF) {
    case SCE_PHYMEMPART_GAME_RW:
    case SCE_PHYMEMPART_GAME:
        return PhyMemPart::Game;
    case SCE_PHYMEMPART_PHYCONT:
        return PhyMemPart::PhyCont;
    case SCE_PHYMEMPART_GAME_CDIALOG:
        return PhyMemPart::GameCDialog;
    case SCE_PHYMEMPART_GAME_CDRAM:
        return PhyMemPart::GameCdram;
    default:
        return PhyMemPart::Other;
    }
}

void count_block(SysmemState &state, SceKernelMemBlockType type, SceSSize size) {
    const MemBlockTypeInfo *info = find_type_info(type);
    state.part_used[static_cast<size_t>(info ? part_of(*info) : PhyMemPart::Other)] += size;
}

SceKernelMemBlockInfo MemBlock::info() const {
    SceKernelMemBlockInfo info{};
    info.size = sizeof(info);
    info.mappedBase = Ptr<void>(vbase);
    info.mappedSize = size;
    // The normal memory type bits of the memory attributes, and an app's read and write access
    info.memoryType = ((type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) >> MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT) & SCE_KERNEL_MEMORY_TYPE_NORMAL;
    info.access = ((type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT) & (SCE_KERNEL_MEMORY_ACCESS_R | SCE_KERNEL_MEMORY_ACCESS_W);
    info.type = type;
    return info;
}

SceUID add_block(KernelState &kernel, SysmemState &state, const char *name, SceKernelMemBlockType type, Address base, SceSize size) {
    const MemBlockRef block = MemBlockRef::make(name, type, base, size);
    state.blocks.emplace(base, block);
    count_block(state, type, size);
    return kernel.objects.add(block, kernel.get_next_uid());
}

SceInt32 find_block(KernelState &kernel, SceUID uid, MemBlockRef &block) {
    block = kernel.objects.find<MemBlock>(uid);
    if (block)
        return 0;
    if (kernel.objects.find(uid))
        return SCE_KERNEL_ERROR_INVALID_UID_CLASS;
    return SCE_KERNEL_ERROR_INVALID_UID;
}

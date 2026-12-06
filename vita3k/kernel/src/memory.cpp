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

#include <bit>

// The rows of the types an app may name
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

// Returns the size a block of the row's type is a multiple of
static SceSize unit_of(const MemBlockTypeInfo &info) {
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

MemBlockKind kind_of(SceKernelMemBlockType type) {
    const bool kernel = type & MEMBLOCK_TYPE_KERNEL_MASK;
    const SceUInt32 partition = type & MEMBLOCK_TYPE_PARTITION_INDEX_MASK;
    const bool uncached = (type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) == MEMBLOCK_TYPE_MEMORY_ATTR_NORMAL_NC;
    MemBlockKind kind{ uncached ? USER_UNCACHED_BASE : USER_MAIN_BASE, PhyMemPart::Game, MEMBLOCK_MIN_ALIGNMENT };
    // A kernel type goes to main memory, a user type by the partition index of its user region
    if (kernel)
        kind.start = USER_MAIN_BASE;
    else if (partition == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDRAM)
        kind.start = USER_CDRAM_BASE;
    else if (partition == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        kind.start = uncached ? USER_CDIALOG_UNCACHED_BASE : USER_CDIALOG_BASE;
    // The part comes from the ScePhyMemPart field, and the common dialog region has its own
    switch (type & MEMBLOCK_TYPE_PHYMEMPART_MASK) {
    case MEMBLOCK_TYPE_PHYMEMPART_CDRAM:
        kind.part = PhyMemPart::GameCdram;
        if (!kernel)
            kind.unit = MEMBLOCK_CDRAM_MIN_ALIGNMENT;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_PHYCONT:
        kind.part = PhyMemPart::PhyCont;
        if (!kernel)
            kind.unit = MEMBLOCK_PHYCONT_MIN_ALIGNMENT;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_CDIALOG:
        kind.part = PhyMemPart::GameCDialog;
        break;
    default:
        break;
    }
    if (partition == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        kind.part = PhyMemPart::GameCDialog;
    return kind;
}

void count_block(SysmemState &state, SceKernelMemBlockType type, SceSSize size) {
    state.part_used[static_cast<size_t>(kind_of(type).part)] += size;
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

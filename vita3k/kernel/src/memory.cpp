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

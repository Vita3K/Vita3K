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

void count_block(SysmemState &state, SceKernelMemBlockType type, SceSSize size) {
    if ((type & MEMBLOCK_TYPE_PARTITION_INDEX_MASK) == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        return;
    switch (type & MEMBLOCK_TYPE_PHYMEMPART_MASK) {
    case MEMBLOCK_TYPE_PHYMEMPART_CDRAM:
        state.allocated_cdram += size;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_PHYCONT:
        state.allocated_phycont += size;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_CDIALOG:
        break;
    default:
        state.allocated_user += size;
        break;
    }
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

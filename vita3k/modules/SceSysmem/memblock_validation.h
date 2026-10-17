// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "SceSysmemForDriver.h"

struct SceKernelAllocMemBlockOpt {
    SceSize size;
    SceUInt32 attr;
    SceSize alignment;
    SceUInt32 uidBaseBlock;
    Ptr<const char> strBaseBlockName;
    SceUInt32 openFlags;
    SceUInt32 capabilities[8];
    SceUInt32 unitSize;
    SceUInt32 extAttr;
};
static_assert(sizeof(SceKernelAllocMemBlockOpt) == 0x40);

inline SceInt32 type_error(SceKernelMemBlockType type) {
    const MemBlockTypeInfo *info = nullptr;
    return check_user_type(type, info);
}

inline bool memblock_type_can_open(SceKernelMemBlockType type) {
    switch (type) {
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_NC_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW:
        return true;
    default:
        return false;
    }
}

inline SceInt32 size_error(SceKernelMemBlockType type, SceSize size) {
    const MemBlockTypeInfo *info = find_type_info(type);
    return info ? check_user_size(*info, size) : SCE_KERNEL_ERROR_ILLEGAL_BLOCK_TYPE;
}

inline SceInt32 alignment_error(SceKernelMemBlockType type, SceSize alignment) {
    const MemBlockTypeInfo *info = find_type_info(type);
    return info ? check_user_alignment(*info, alignment) : SCE_KERNEL_ERROR_ILLEGAL_BLOCK_TYPE;
}

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <kernel/types.h>
#include <kernel/update_package.h>
#include <module/module.h>

enum SceSblUsSpkgType : int {
    SCE_SBL_US_SPKG_TYPE_SYSTEM = 1,
    SCE_SBL_US_SPKG_TYPE_UNKNOWN_3 = 3,
    SCE_SBL_US_SPKG_TYPE_UNKNOWN_4 = 4,
    SCE_SBL_US_SPKG_TYPE_SYSCON_FIRMWARE = 8,
    SCE_SBL_US_SPKG_TYPE_BOOT_LOADER = 9,
    SCE_SBL_US_SPKG_TYPE_VS0 = 10,
    SCE_SBL_US_SPKG_TYPE_CP = 11,
    SCE_SBL_US_SPKG_TYPE_MOTION_FIRMWARE = 12,
    SCE_SBL_US_SPKG_TYPE_BBMC_FIRMWARE = 13,
    SCE_SBL_US_SPKG_TYPE_MAGNETOMETER_FIRMWARE = 15,
    SCE_SBL_US_SPKG_TYPE_TOUCH_CONFIG = 16,
    SCE_SBL_US_SPKG_TYPE_TOUCH_FIRMWARE = 17,
    SCE_SBL_US_SPKG_TYPE_BIC_FIRMWARE = 18,
    SCE_SBL_US_SPKG_TYPE_BIC_DATA_FLASH = 19,
    SCE_SBL_US_SPKG_TYPE_SYSCON_CONFIG = 20,
    SCE_SBL_US_SPKG_TYPE_OS0_PATCH = 21,
    SCE_SBL_US_SPKG_TYPE_VS0_PATCH = 22,
    SCE_SBL_US_SPKG_TYPE_MANUFACTURING = 23,
    SCE_SBL_US_SPKG_TYPE_SYSCON_DOWNLOADER = 25,
    SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH = 27,
    SCE_SBL_US_SPKG_TYPE_PREINSTALL_DATA_PATCH = 28,
};

struct SceSblUsSpkgInfo {
    SceSize size;
    SceUInt32 version;
    SceUInt8 status[4];
    SceUInt32 reserved2;
};
static_assert(sizeof(SceSblUsSpkgInfo) == 0x10);

DECL_EXPORT(int, sceSblUsAllocateBuffer, SceSize size, Ptr<Ptr<void>> buffer);
DECL_EXPORT(int, sceSblUsExtractSpackage, int package_type, Ptr<SceKernelSpackageArgs> request, Ptr<SceUInt32> result);
DECL_EXPORT(int, sceSblUsInspectSpackage, int package_type, Ptr<SceKernelSpackageArgs> request, Ptr<SceUInt32> result);
DECL_EXPORT(int, sceSblUsGetExtractSpackage, int operation, SceUInt32 handle, Ptr<SceKernelSpackageArgs> request);
DECL_EXPORT(int, sceSblUsGetSpkgInfo, int package_type, Ptr<SceSblUsSpkgInfo> info);
DECL_EXPORT(int, sceSblUsGetStatus, int operation, SceUInt32 handle, Ptr<SceKernelSpackageArgs> status);
DECL_EXPORT(int, sceSblUsReleaseBuffer, Ptr<void> buffer);

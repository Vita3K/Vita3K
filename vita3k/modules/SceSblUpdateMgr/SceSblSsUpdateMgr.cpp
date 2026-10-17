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

#include "SceSblSsUpdateMgr.h"
#include <modules/system_version.h>

EXPORT(int, sceSblUsAllocateBuffer) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsCheckSystemIntegrity) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsExtractSpackage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsGetApplicableVersion) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsGetExtractSpackage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsGetSpkgInfo, int package_type, SceSblUsSpkgInfo *info) {
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    LOG_DEBUG("package type: {}", package_type);
    *info = {};
    info->size = sizeof(*info);
    info->version = EMULATED_SYSTEM_VERSION | 0x11;
    return STUBBED("Using compatibility system version 3.74");
}

EXPORT(int, sceSblUsGetStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsGetUpdateMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateOngoing) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInspectSpackage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsPowerControl) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsReleaseBuffer) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetSwInfoBin) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetSwInfoInt) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetSwInfoStr) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetUpdateMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsUpdateSpackage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPup) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupAdditionalSign) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupHeader) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupSegment) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupSegmentById) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupWatermark) {
    return UNIMPLEMENTED();
}

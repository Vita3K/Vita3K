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

#include "SceFios2Kernel.h"
#include <module/module.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2Kernel);

struct sceFiosKernelOverlayResolveWithRangeSync02_opt {
    Ptr<char> out_path;
    SceSize max_path;
    SceUInt8 min_order;
    SceUInt8 max_order;
    SceUInt8 reserved0[2];
    SceUInt32 reserved1;
    SceSize out_path_buffer_size;
    SceUInt32 reserved2[2];
};
static_assert(sizeof(sceFiosKernelOverlayResolveWithRangeSync02_opt) == 0x1C);
EXPORT(int, sceFiosKernelOverlayAddForProcess02, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    TRACY_FUNC(sceFiosKernelOverlayAddForProcess02, pid, pOverlay, pOutID);
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, pid, pOverlay, pOutID);
}

EXPORT(int, sceFiosKernelOverlayGetInfoForProcess02, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    TRACY_FUNC(sceFiosKernelOverlayGetInfoForProcess02, pid, id, pOutOverlay);
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, pid, id, pOutOverlay);
}

EXPORT(int, sceFiosKernelOverlayGetList02, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const void> args) {
    TRACY_FUNC(sceFiosKernelOverlayGetList02, pid, min_order, max_order, args);
    return CALL_EXPORT(_sceFiosKernelOverlayGetList, pid, min_order, max_order, args);
}

EXPORT(int, sceFiosKernelOverlayGetRecommendedScheduler02) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosKernelOverlayModifyForProcess02) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosKernelOverlayRemoveForProcess02, SceUID pid, SceUID id) {
    TRACY_FUNC(sceFiosKernelOverlayRemoveForProcess02, pid, id);
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, pid, id);
}

EXPORT(int, sceFiosKernelOverlayResolveSync02, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    TRACY_FUNC(sceFiosKernelOverlayResolveSync02, pid, resolveFlag, pInPath, opt);
    return CALL_EXPORT(_sceFiosKernelOverlayResolveSync, pid, resolveFlag, pInPath, opt);
}

EXPORT(int, sceFiosKernelOverlayResolveWithRangeSync02, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    TRACY_FUNC(sceFiosKernelOverlayResolveWithRangeSync02, pid, resolveFlag, pInPath, opt);
    return CALL_EXPORT(_sceFiosKernelOverlayResolveWithRangeSync, pid, resolveFlag, pInPath, opt);
}

EXPORT(int, sceFiosKernelOverlayThreadIsDisabled02) {
    TRACY_FUNC(sceFiosKernelOverlayThreadIsDisabled02);
    return CALL_EXPORT(_sceFiosKernelOverlayThreadIsDisabled);
}

EXPORT(int, sceFiosKernelOverlayThreadSetDisabled02, int disabled) {
    TRACY_FUNC(sceFiosKernelOverlayThreadSetDisabled02, disabled);
    return CALL_EXPORT(_sceFiosKernelOverlayThreadSetDisabled, disabled);
}

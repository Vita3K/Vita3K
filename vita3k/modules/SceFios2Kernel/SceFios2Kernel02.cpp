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

EXPORT(int, sceFiosKernelOverlayGetRecommendedScheduler02) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosKernelOverlayModifyForProcess02) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosKernelOverlayAddForProcess02, SceUID pid, const SceFiosProcessOverlay *overlay, SceUID *out_id) {
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, pid, overlay, out_id);
}

EXPORT(int, sceFiosKernelOverlayGetInfoForProcess02, SceUID pid, SceUID id, SceFiosProcessOverlay *out) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, pid, id, out);
}

EXPORT(int, sceFiosKernelOverlayGetList02, SceUID pid, uint8_t low, uint8_t high, const FiosListOptions *opt) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetList, pid, low, high, opt);
}

EXPORT(int, sceFiosKernelOverlayRemoveForProcess02, SceUID pid, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, pid, id);
}

EXPORT(int, sceFiosKernelOverlayThreadIsDisabled02) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadIsDisabled);
}

EXPORT(int, sceFiosKernelOverlayThreadSetDisabled02, int disabled) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadSetDisabled, disabled);
}

EXPORT(int, sceFiosKernelOverlayResolveWithRangeSync02, SceUID pid, int mode, const char *input, const FiosRangeOptions *opt) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveWithRangeSync, pid, mode, input, opt);
}

EXPORT(int, sceFiosKernelOverlayResolveSync02, SceUID pid, int mode, const char *input, const FiosResolveOptions *opt) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveSync, pid, mode, input, opt);
}

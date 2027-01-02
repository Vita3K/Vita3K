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

#include <kernel/types.h>
#include <module/module.h>

struct SceFiosProcessOverlay;
struct SceFiosKernelDH;
struct SceIoDirent;

DECL_EXPORT(int, _sceFiosKernelOverlayGetList, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const void> args);
DECL_EXPORT(int, _sceFiosKernelOverlayAdd, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID);
DECL_EXPORT(int, _sceFiosKernelOverlayAddForProcess, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID);
DECL_EXPORT(int, _sceFiosKernelOverlayGetInfo, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay);
DECL_EXPORT(int, _sceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay);
DECL_EXPORT(int, _sceFiosKernelOverlayRemove, SceUID id);
DECL_EXPORT(int, _sceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id);
DECL_EXPORT(int, _sceFiosKernelOverlayResolveSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt);
DECL_EXPORT(int, sceFiosKernelOverlayAddForProcess02, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID);
DECL_EXPORT(int, sceFiosKernelOverlayGetInfoForProcess02, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay);
DECL_EXPORT(int, sceFiosKernelOverlayRemoveForProcess02, SceUID pid, SceUID id);
DECL_EXPORT(int, _sceFiosKernelOverlayResolveSyncForDriver, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceSize maxPath);
// Internal kernel-buffer entry point; these two character buffers are host memory, not guest pointers.
DECL_EXPORT(int, _sceFiosKernelOverlayResolveSyncForDriverWithBuffers, SceUID pid, int resolveFlag, const char *input_path, char *output_path, SceSize maxPath);
DECL_EXPORT(int, _sceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt);
DECL_EXPORT(int, _sceFiosKernelOverlayThreadIsDisabled);
DECL_EXPORT(int, _sceFiosKernelOverlayThreadSetDisabled, int disabled);
DECL_EXPORT(int, ksceFiosKernelOverlayResolveSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceSize maxPath);
DECL_EXPORT(int, ksceFiosKernelOverlayDHOpenSync, Ptr<Ptr<SceFiosKernelDH>> out_dh, Ptr<const char> path, SceUInt32 min_order, SceUInt32 max_order);
DECL_EXPORT(int, ksceFiosKernelOverlayDHReadSync, Ptr<SceFiosKernelDH> dh, Ptr<SceIoDirent> dirent);
DECL_EXPORT(int, ksceFiosKernelOverlayDHCloseSync, Ptr<SceFiosKernelDH> dh);
// Internal driver calls use host buffers; these are not guest-pointer exports.
DECL_EXPORT(int, sceFiosKernelOverlayDHOpenSyncForDriver, SceUID *out_dh, const char *path, SceUInt8 min_order, SceUInt8 max_order);
DECL_EXPORT(int, sceFiosKernelOverlayDHReadSyncForDriver, SceUID dh, SceIoDirent *dirent);
DECL_EXPORT(int, sceFiosKernelOverlayDHCloseSyncForDriver, SceUID dh);

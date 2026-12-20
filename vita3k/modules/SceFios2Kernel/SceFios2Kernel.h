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

#include <io/types.h>
#include <module/module.h>

struct FiosListOptions {
    Ptr<SceUID> ids;
    SceSize capacity;
    Ptr<SceSize> count;
    SceSize bytes;
    uint32_t reserved[2];
};

struct FiosResolveOptions {
    Ptr<char> output;
    SceSize limit;
    SceSize input_size;
    SceSize output_size;
    uint32_t reserved[2];
};

struct FiosRangeOptions {
    Ptr<char> output;
    SceSize limit;
    uint8_t low;
    uint8_t high;
    uint16_t padding;
    SceSize input_size;
    SceSize output_size;
    uint32_t reserved[2];
};

static_assert(sizeof(FiosRangeOptions) == 0x1C);

DECL_EXPORT(int, _sceFiosKernelOverlayAddForProcess, SceUID pid, const SceFiosProcessOverlay *overlay, SceUID *out_id);
DECL_EXPORT(int, _sceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, SceFiosProcessOverlay *out);
DECL_EXPORT(int, _sceFiosKernelOverlayGetList, SceUID pid, uint8_t low, uint8_t high, const FiosListOptions *opt);
DECL_EXPORT(int, _sceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id);
DECL_EXPORT(int, _sceFiosKernelOverlayThreadIsDisabled);
DECL_EXPORT(int, _sceFiosKernelOverlayThreadSetDisabled, int disabled);
DECL_EXPORT(int, _sceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int mode, const char *input, const FiosRangeOptions *opt);
DECL_EXPORT(int, _sceFiosKernelOverlayResolveSync, SceUID pid, int mode, const char *input, const FiosResolveOptions *opt);

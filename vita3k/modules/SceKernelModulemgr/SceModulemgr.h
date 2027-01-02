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

#include <module/module.h>

#include <kernel/types.h>

// The flags, option and status of a module syscall, which libkernel moves into a block
struct SceKernelModuleCall_opt {
    SceUInt32 flags;
    Ptr<const void> option;
    Ptr<SceInt32> status;
    SceUInt32 reserved;
};
static_assert(sizeof(SceKernelModuleCall_opt) == 0x10);

struct SceKernelULMOption {
    SceSize size;
};

DECL_EXPORT(int, sceKernelGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info);
DECL_EXPORT(SceUID, ksceKernelSearchModuleByName, Ptr<const char> module_name);
DECL_EXPORT(SceUID, _sceKernelLoadModule, Ptr<const char> path, int flags, Ptr<const SceKernelLMOption> option);
DECL_EXPORT(SceUID, _sceKernelLoadStartModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt);
DECL_EXPORT(SceUID, _sceKernelOpenModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt);
DECL_EXPORT(int, _sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt);
DECL_EXPORT(int, _sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt);
DECL_EXPORT(int, _sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt);
DECL_EXPORT(int, _sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt);
DECL_EXPORT(int, ksceKernelStopUnloadModule, SceUID modid, SceSize args, Ptr<const void> argp, int flags, SceKernelULMOption *option, int *status);

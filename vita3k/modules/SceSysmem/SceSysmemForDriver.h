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

#include <kernel/memory.h>
#include <kernel/types.h>
#include <module/module.h>

DECL_EXPORT(SceUID, ksceKernelAllocMemBlock, Ptr<const char> name, SceKernelMemBlockType type, SceSize size, Ptr<SceKernelAllocMemBlockOptKernel> opt);
DECL_EXPORT(int, ksceKernelGetMemBlockBase, SceUID uid, Ptr<Ptr<void>> basep);
DECL_EXPORT(int, ksceKernelFreeMemBlock, SceUID uid);
DECL_EXPORT(SceUID, kscePUIDOpenByGUID, SceUID pid, SceUID guid);
DECL_EXPORT(SceUID, ksceKernelCreateHeap, Ptr<const char> name, SceSize size, Ptr<const SceKernelHeapCreateOpt> opt);
DECL_EXPORT(int, ksceKernelDeleteHeap, SceUID heap_id);
DECL_EXPORT(SceInt32, sceKernelShrinkHeap, SceUID heap_id);
DECL_EXPORT(int, ksceKernelVAtoPA, Ptr<const void> va, Ptr<Address> pa);

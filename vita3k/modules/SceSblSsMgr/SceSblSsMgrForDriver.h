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
#include <mem/ptr.h>
#include <module/module.h>

DECL_EXPORT(int, sceSblSsGetNvsData, SceUInt32 area, Ptr<void> buffer, SceSize size);
DECL_EXPORT(int, sceSblSsSetNvsData, SceUInt32 area, Ptr<const void> buffer, SceSize size);
DECL_EXPORT(int, SceSblSsMgrForDriver_82B5DCEF, Ptr<const void> src, Ptr<void> dst, int size, Ptr<const void> key, int key_bits, Ptr<void> iv, int coherent);
DECL_EXPORT(int, SceSblSsMgrForDriver_9641374E, Ptr<const void> src, Ptr<void> dst, SceSize size, Ptr<void> iv, int coherent, SceUInt32 command, SceUInt32 flags);

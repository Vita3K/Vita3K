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

#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>

struct SceKernelBacktraceBlock {
    Ptr<SceUInt32> count;
    SceInt32 mode;
    SceUInt32 reserved[2];
};
static_assert(sizeof(SceKernelBacktraceBlock) == 0x10);

// Reads the block and refuses the backtrace without writing the count
EXPORT(SceInt32, _sceKernelBacktrace, SceUID thread, Ptr<void> frames, SceSize size, Ptr<const SceKernelBacktraceBlock> block) {
    if (!is_valid_addr_len(emuenv.mem, block.address(), sizeof(SceKernelBacktraceBlock)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PERMISSION);
}

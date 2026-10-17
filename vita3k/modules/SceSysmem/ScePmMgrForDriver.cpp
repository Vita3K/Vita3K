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

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <module/module.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(ScePmMgrForDriver);

EXPORT(int, sceSblPmMgrGetProductMode, Ptr<SceUInt32> product_mode) {
    TRACY_FUNC(sceSblPmMgrGetProductMode, product_mode);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    auto output = product_mode.get(caller->cpu->mem);
    if (!output)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    *output = 0;
    return SCE_KERNEL_OK;
}

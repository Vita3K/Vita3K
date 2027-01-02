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

#include "SceSblRng.h"

#include <cpu/state.h>
#include <io/io.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>

#include <array>
#include <kernel/state.h>
#include <kernel/types.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceSblRng);

// The most bytes a call gives
constexpr unsigned int RANDOM_NUMBER_MAX = 0x40;
constexpr SceInt32 SCE_RNG_ERROR_INVALID_ARGUMENT = static_cast<SceInt32>(0x810C0000u);

static int get_random_number(EmuEnvState &emuenv, SceUID thread_id, Ptr<void> output, unsigned int size, int size_error, const char *export_name) {
    if (!output)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (size > RANDOM_NUMBER_MAX)
        return RET_ERROR(size_error);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!is_writable_addr_len(mem, output.address(), size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    std::array<uint64_t, RANDOM_NUMBER_MAX / sizeof(uint64_t)> values;
    emuenv.kernel.random_numbers(values);
    if (!copy_to_guest(mem, output.address(), values.data(), size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetRandomNumber, Ptr<void> output, unsigned int size) {
    TRACY_FUNC(_sceKernelGetRandomNumber, output, size);
    return get_random_number(emuenv, thread_id, output, size, SCE_KERNEL_ERROR_NO_MEMORY, export_name);
}

EXPORT(int, sceSblRngPseudoRandomNumber, Ptr<void> output, unsigned int size) {
    TRACY_FUNC(sceSblRngPseudoRandomNumber, output, size);
    return get_random_number(emuenv, thread_id, output, size, SCE_RNG_ERROR_INVALID_ARGUMENT, export_name);
}

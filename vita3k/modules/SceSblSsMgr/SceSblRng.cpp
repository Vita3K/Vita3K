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

#include <io/io.h>
#include <mem/functions.h>
#include <module/module.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <kernel/types.h>
#include <random>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceSblRng);

// The most bytes a call gives
constexpr unsigned int RANDOM_NUMBER_MAX = 0x40;

// The buffer is checked first, then the size, and the number is written only when the whole buffer is mapped
EXPORT(int, _sceKernelGetRandomNumber, Ptr<void> output, unsigned int size) {
    TRACY_FUNC(_sceKernelGetRandomNumber, output, size);
    if (!output)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (size > RANDOM_NUMBER_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    if (!is_valid_addr_len(emuenv.mem, output.address(), size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    thread_local std::random_device dev;
    thread_local std::mt19937_64 mt(dev());
    std::array<uint64_t, RANDOM_NUMBER_MAX / sizeof(uint64_t)> values;
    std::ranges::generate(values, [] { return mt(); });
    copy_to_guest(emuenv.mem, output.address(), values.data(), size);
    return SCE_KERNEL_OK;
}

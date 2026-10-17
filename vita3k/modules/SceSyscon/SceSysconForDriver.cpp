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
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/log.h>
#include <util/tracy.h>

#include <cstring>
#include <mutex>
#include <span>

TRACY_MODULE_NAME(SceSysconForDriver);

namespace {

void warn_syscon_unavailable() {
    static std::once_flag warning;
    std::call_once(warning, [] {
        LOG_WARN("Syscon hardware is not emulated; returning empty/default values");
    });
}

template <typename T>
SceInt32 clear_guest_memory(const char *export_name, MemState &mem, Ptr<T> output, size_t size) {
    if (!output)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const GuestMemoryRange range{ output.address(), static_cast<SceSize>(size) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    std::memset(output.get(mem), 0, size);
    unpin_guest_memory(mem, pin);
    return SCE_KERNEL_OK;
}

} // namespace

EXPORT(int, SceSysconForDriver_8351526D, Ptr<void> callback, Ptr<void> argument) {
    TRACY_FUNC(SceSysconForDriver_8351526D, callback, argument);
    warn_syscon_unavailable();
    return 0;
}

EXPORT(int, SceSysconForDriver_299B1CE7, uint32_t offset, Ptr<void> data, uint32_t size) {
    TRACY_FUNC(SceSysconForDriver_299B1CE7, offset, data, size);
    warn_syscon_unavailable();
    if (!size || size > 24 || offset > 0x100 || size > 0x100 - offset)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return clear_guest_memory(export_name, caller->cpu->mem, data, size);
}

EXPORT(int, SceSysconForDriver_3168F3AF, Ptr<uint32_t> value, Ptr<uint32_t> extension) {
    TRACY_FUNC(SceSysconForDriver_3168F3AF, value, extension);
    warn_syscon_unavailable();
    if (!value)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const int result = clear_guest_memory(export_name, mem, value, sizeof(uint32_t));
    if (result < 0 || !extension)
        return result;
    return clear_guest_memory(export_name, mem, extension, sizeof(uint32_t));
}

EXPORT(int, SceSysconForDriver_51164951, uint32_t value, uint32_t extension) {
    TRACY_FUNC(SceSysconForDriver_51164951, value, extension);
    warn_syscon_unavailable();
    return 0;
}

EXPORT(int, SceSysconForDriver_55DF1C9B) {
    TRACY_FUNC(SceSysconForDriver_55DF1C9B);
    warn_syscon_unavailable();
    return 0;
}

EXPORT(int, SceSysconForDriver_D7BEFF8B, Ptr<uint32_t> value) {
    TRACY_FUNC(SceSysconForDriver_D7BEFF8B, value);
    warn_syscon_unavailable();
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return clear_guest_memory(export_name, caller->cpu->mem, value, sizeof(uint32_t));
}

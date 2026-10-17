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

#include "SceSblSsMgrForDriver.h"
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>

TRACY_MODULE_NAME(SceSblSsMgrForDriver);

namespace {

struct NvsArea {
    SceUInt32 offset;
    SceSize size;
};

constexpr std::array<NvsArea, 6> nvs_areas{ {
    { 0x4A4, 0x04 },
    { 0x500, 0x01 },
    { 0x482, 0x01 },
    { 0x4E0, 0x20 },
    { 0x483, 0x01 },
    { 0x486, 0x01 },
} };
constexpr SceSize nvs_storage_size = 0x501;
constexpr SceInt32 sbl_error_invalid_argument = static_cast<SceInt32>(0x800F0016u);

std::mutex nvs_mutex;
std::array<uint8_t, nvs_storage_size> nvs_storage{};

bool valid_nvs_size(SceSize size) {
    return size == 1 || size == 2 || size == 4 || size == 8 || size == 0x10 || size == 0x20;
}

const NvsArea *get_nvs_area(SceUInt32 area, Ptr<const void> buffer, SceSize size) {
    if (area >= nvs_areas.size() || !buffer || !valid_nvs_size(size))
        return nullptr;

    const NvsArea &nvs_area = nvs_areas[area];
    return size >= nvs_area.size ? &nvs_area : nullptr;
}

const NvsArea *get_nvs_area(SceUInt32 area, Ptr<void> buffer, SceSize size) {
    return get_nvs_area(area, Ptr<const void>(buffer), size);
}

} // namespace

EXPORT(int, sceSblSsSetNvsData, SceUInt32 area, Ptr<const void> buffer, SceSize size) {
    TRACY_FUNC(sceSblSsSetNvsData, area, buffer, size);
    const NvsArea *nvs_area = get_nvs_area(area, buffer, size);
    if (!nvs_area)
        return RET_ERROR(sbl_error_invalid_argument);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    std::array<uint8_t, 0x20> value{};
    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, buffer.address(), nvs_area->size) || !read_guest_memory(mem, buffer.address(), value.data(), nvs_area->size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const std::lock_guard lock(nvs_mutex);
    std::copy_n(value.begin(), nvs_area->size, nvs_storage.begin() + nvs_area->offset);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblSsGetNvsData, SceUInt32 area, Ptr<void> buffer, SceSize size) {
    TRACY_FUNC(sceSblSsGetNvsData, area, buffer, size);
    const NvsArea *nvs_area = get_nvs_area(area, buffer, size);
    if (!nvs_area)
        return RET_ERROR(sbl_error_invalid_argument);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    std::array<uint8_t, 0x20> value{};
    {
        const std::lock_guard lock(nvs_mutex);
        std::copy_n(nvs_storage.begin() + nvs_area->offset, nvs_area->size, value.begin());
    }

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, buffer.address(), nvs_area->size) || !write_guest_memory(mem, buffer.address(), value.data(), nvs_area->size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return SCE_KERNEL_OK;
}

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

#include <module/module.h>

#include <kernel/state.h>
#include <mem/functions.h>
#include <touch/state.h>
#include <touch/touch.h>
#include <util/tracy.h>

#include <array>
#include <cstdint>
#include <mutex>

TRACY_MODULE_NAME(SceTouchForDriver);

EXPORT(int, SceTouchForDriver_3F3FBF69, Ptr<const void> priorities) {
    TRACY_FUNC(SceTouchForDriver_3F3FBF69, priorities);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!priorities || !caller)
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);

    auto &mem = caller->cpu->mem;
    uint32_t count = 0;
    if (!is_valid_addr_len(mem, priorities.address(), sizeof(count))
        || !read_guest_memory(mem, priorities.address(), &count, sizeof(count))
        || count > emuenv.touch.process_priorities.size())
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);

    const uint32_t input_size = sizeof(count) + count * sizeof(SceUID);
    if (!is_valid_addr_len(mem, priorities.address(), input_size))
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);

    std::array<SceUID, 16> process_ids{};
    if (count && !read_guest_memory(mem, priorities.address() + sizeof(count), process_ids.data(), count * sizeof(SceUID)))
        return RET_ERROR(SCE_TOUCH_ERROR_INVALID_ARG);

    const std::lock_guard lock(emuenv.touch.process_priority_mutex);
    std::copy_n(process_ids.begin(), count, emuenv.touch.process_priorities.begin());
    emuenv.touch.process_priority_count = count;
    emuenv.touch.process_priority_enabled = true;
    return SCE_TOUCH_OK;
}

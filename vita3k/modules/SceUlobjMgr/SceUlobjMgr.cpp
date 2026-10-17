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

#include "../SceSysmem/secondary_memblock.h"
#include <kernel/state.h>
#include <mem/functions.h>
#include <modules/system_version.h>

#include <algorithm>
#include <mutex>

namespace {

constexpr SceUInt32 ULOBJMGR_PROTOCOL_MIN = 0x01800000;
constexpr SceUInt32 ULOBJMGR_SDK_VERSION_MAX = EMULATED_SYSTEM_VERSION & 0xFFFF0000;
constexpr SceUInt32 ULOBJMGR_MAX_OBJECTS = 0x02000000;
constexpr SceUInt32 ULOBJMGR_ENTRY_END = 0xFFFFFFF8;

struct UlobjMgrProcessState {
    std::mutex mutex;
    bool active = false;
    bool secondary = false;
    SceUID memblock_id = -1;
    Address user_base = 0;
    Block primary_allocation;
};

} // namespace

EXPORT(int, _sceUlobjMgrRegisterLibultProtocolRevision, SceUInt32 revision) {
    return revision >= ULOBJMGR_PROTOCOL_MIN && (revision & 0xFFFF) != 0
        ? SCE_KERNEL_OK
        : RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
}

EXPORT(int, _sceUlobjMgrStartSupportingUserlevelObject, SceUInt32 numEntries, SceUInt32 sdkVersion, Ptr<Ptr<void>> pUserBase) {
    if (!pUserBase)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (sdkVersion > ULOBJMGR_SDK_VERSION_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_UNSUP);
    if (numEntries > ULOBJMGR_MAX_OBJECTS)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    if (!numEntries)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    MemState &mem = caller->cpu->mem;
    auto *object_store = emuenv.kernel.get_process_object_store(mem);
    if (!object_store)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    const auto state = object_store->get_or_create<UlobjMgrProcessState>();
    const std::lock_guard state_lock(state->mutex);
    if (state->active)
        return RET_ERROR(SCE_KERNEL_ERROR_ALREADY_REGISTERED);

    const uint64_t allocation_size = (static_cast<uint64_t>(numEntries) * sizeof(SceUInt32) + 16 + 0xFFF) & ~uint64_t(0xFFF);
    const SceSize size = static_cast<SceSize>(allocation_size);
    Address base = 0;
    SceUID memblock_id = -1;
    Block primary_allocation;
    std::shared_ptr<SecondaryMemblockState> memblocks;

    if (&mem != &emuenv.mem) {
        memblocks = emuenv.kernel.secondary_memblocks(mem, std::make_shared<SecondaryMemblockState>());
        if (!memblocks)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
        memblock_id = emuenv.kernel.get_next_uid();
        const int allocation_result = secondary_alloc_block(*memblocks, mem, memblock_id,
            "SceUlobjMgrUser", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, size, MEMBLOCK_MIN_ALIGNMENT, false);
        if (allocation_result < 0)
            return RET_ERROR(allocation_result);

        {
            const std::lock_guard memblock_lock(memblocks->mutex);
            const auto block = memblocks->blocks.find(memblock_id);
            if (block != memblocks->blocks.end())
                base = block->second.info.mappedBase.address();
        }
        if (!base) {
            secondary_free_block(*memblocks, memblock_id, false);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    } else {
        base = alloc_aligned(mem, size, "SceUlobjMgrUser", STANDARD_PAGE_SIZE, user_main_memory_start);
        if (!base)
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        primary_allocation = Block(base, [&mem](Address address) { free(mem, address); });
    }

    const GuestMemoryRange allocation_range{ base, size };
    const uint64_t pin = pin_guest_memory(mem, std::span(&allocation_range, 1));
    if (!pin) {
        if (memblocks)
            secondary_free_block(*memblocks, memblock_id, false);
        else
            primary_allocation = nullptr;
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    auto *words = Ptr<SceUInt32>(base).get(mem);
    std::fill_n(words, size / sizeof(SceUInt32), 0);
    SceUInt32 *entries = words + 4;
    for (SceUInt32 i = 0; i + 1 < numEntries; ++i)
        entries[i] = (i + 1) * 8;
    entries[numEntries - 1] = ULOBJMGR_ENTRY_END;
    unpin_guest_memory(mem, pin);

    if (!write_guest_memory(mem, pUserBase.address(), &base, sizeof(base))) {
        if (memblocks)
            secondary_free_block(*memblocks, memblock_id, false);
        else
            primary_allocation = nullptr;
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    state->secondary = static_cast<bool>(memblocks);
    state->memblock_id = memblock_id;
    state->user_base = base;
    state->primary_allocation = std::move(primary_allocation);
    state->active = true;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceUlobjMgrStopSupportingUserlevelObject) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    MemState &mem = caller->cpu->mem;
    auto *object_store = emuenv.kernel.get_process_object_store(mem);
    if (!object_store)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    const auto state = object_store->get_or_create<UlobjMgrProcessState>();
    const std::lock_guard state_lock(state->mutex);
    if (!state->active)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);

    if (state->secondary) {
        const auto memblocks = emuenv.kernel.secondary_memblocks(mem, std::make_shared<SecondaryMemblockState>());
        if (!memblocks)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
        const int result = secondary_free_block(*memblocks, state->memblock_id, false);
        if (result < 0)
            return RET_ERROR(result);
    } else {
        state->primary_allocation = nullptr;
    }

    state->active = false;
    state->secondary = false;
    state->memblock_id = -1;
    state->user_base = 0;
    return SCE_KERNEL_OK;
}

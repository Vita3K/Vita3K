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

#include "../SceSblSsMgr/SceSblSsMgrForDriver.h"
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/tracy.h>

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

TRACY_MODULE_NAME(SceDmacmgrForDriver);

struct GuestDmaOpEncDec {
    SceUInt32 keyring;
    Address iv;
    SceUInt32 iv_coherency_mask;
    SceUInt32 reserved;
    std::array<uint8_t, 0x40> key;
};

struct GuestDmaOpDirectParam {
    Address src;
    Address dst;
    SceUInt32 len;
    SceUInt32 cmd;
    SceUInt32 block_size;
    SceUInt32 coherency_mask;
    SceUInt32 set_value;
    GuestDmaOpEncDec enc_dec;
};

static_assert(sizeof(GuestDmaOpEncDec) == 0x50);
static_assert(sizeof(GuestDmaOpDirectParam) == 0x6C);

struct GuestDmaOperation {
    bool assigned = false;
    bool setup = false;
    bool queued = false;
    bool completed = false;
    SceUInt32 dmac_id = 0;
    SceUInt32 channel = 0;
    Address param_address = 0;
    GuestDmaOpDirectParam param{};
    int completion_result = SCE_KERNEL_OK;
};

struct DmacManagerState {
    std::mutex mutex;
    std::condition_variable completion_cv;
    SceUInt32 next_id = 0x1001;
    std::unordered_map<SceInt32, std::shared_ptr<GuestDmaOperation>> operations;
};

static int get_dmac_manager_state(EmuEnvState &emuenv, SceUID thread_id,
    std::shared_ptr<DmacManagerState> &state, MemState *&mem, const char *export_name) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    mem = &caller->cpu->mem;
    ObjectStore *const objects = emuenv.kernel.get_process_object_store(*mem);
    if (!objects)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    state = objects->get_or_create<DmacManagerState>();
    return SCE_KERNEL_OK;
}

static int execute_dmac5_operation(EmuEnvState &emuenv, SceUID thread_id, MemState &mem,
    const GuestDmaOperation &operation, const char *export_name) {
    const GuestDmaOpDirectParam &param = operation.param;
    const SceUInt32 command = param.cmd & ~0x3000u;
    const SceUInt32 kind = command & 7;
    const SceSize size = param.len & 0x00FFFFFFu;

    if (!size)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    if (kind == 4) {
        std::array<uint8_t, 64> random_bytes{};
        if (size > random_bytes.size() || !param.dst
            || !is_valid_addr_len(mem, param.dst, size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        if (RAND_bytes(random_bytes.data(), static_cast<int>(size)) != 1) {
            LOG_ERROR("SceDmacmgr: software DMAC5 random generation failed");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        if (!write_guest_memory(mem, param.dst, random_bytes.data(), size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return SCE_KERNEL_OK;
    }

    if (kind == 3) {
        const SceUInt32 flags = command & 0xC00u;
        const SceUInt32 hash_command = command & ~0xC00u;
        return CALL_EXPORT(SceSblSsMgrForDriver_9641374E,
            Ptr<const void>(param.src), Ptr<void>(param.dst), size,
            Ptr<void>(param.enc_dec.iv), param.coherency_mask != 0,
            hash_command, flags);
    }

    if (kind == 1 || kind == 2) {
        if ((command & 0x38u) != 0x20u || (command & 0x80u) == 0) {
            LOG_ERROR("SceDmacmgr: unsupported DMAC5 cipher command {} (hardware key slots/modes are not emulated)",
                log_hex(command));
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }

        int key_bits = 0;
        switch (command & 0x300u) {
        case 0x100u:
            key_bits = 128;
            break;
        case 0x200u:
            key_bits = 192;
            break;
        case 0x300u:
            key_bits = 256;
            break;
        default:
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }

        const Address key_offset = static_cast<Address>(offsetof(GuestDmaOpDirectParam, enc_dec)
            + offsetof(GuestDmaOpEncDec, key));
        if (operation.param_address > std::numeric_limits<Address>::max() - key_offset)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return CALL_EXPORT(SceSblSsMgrForDriver_82B5DCEF,
            Ptr<const void>(param.src), Ptr<void>(param.dst), static_cast<int>(size),
            Ptr<const void>(operation.param_address + key_offset), key_bits,
            Ptr<void>(param.enc_dec.iv), param.coherency_mask != 0);
    }

    if (kind == 0) {
        if (!param.src || !param.dst || !is_valid_addr_len(mem, param.src, size)
            || !is_valid_addr_len(mem, param.dst, size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        std::vector<uint8_t> buffer;
        try {
            buffer.resize(size);
        } catch (const std::bad_alloc &) {
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        if (!read_guest_memory(mem, param.src, buffer.data(), size)
            || !write_guest_memory(mem, param.dst, buffer.data(), size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return SCE_KERNEL_OK;
    }

    if (kind == 0xC) {
        if (!param.dst || !is_valid_addr_len(mem, param.dst, size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        std::array<uint8_t, 4096> fill{};
        fill.fill(static_cast<uint8_t>(param.set_value));
        for (SceSize offset = 0; offset < size;) {
            const SceSize chunk_size = std::min<SceSize>(size - offset, static_cast<SceSize>(fill.size()));
            if (!write_guest_memory(mem, param.dst + offset, fill.data(), chunk_size))
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            offset += chunk_size;
        }
        return SCE_KERNEL_OK;
    }

    LOG_ERROR("SceDmacmgr: unsupported DMAC5 operation {}", log_hex(command));
    return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
}

EXPORT(SceInt32, sceKernelDmaOpAlloc, Ptr<const char> name) {
    TRACY_FUNC(sceKernelDmaOpAlloc, name);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;

    const std::lock_guard lock(state->mutex);
    for (SceUInt32 attempts = 0; attempts < 0x3FFFFFFFu; ++attempts) {
        if (state->next_id < 0x1001 || state->next_id > 0x7FFFFFFFu)
            state->next_id = 0x1001;
        const SceInt32 id = static_cast<SceInt32>(state->next_id);
        state->next_id += 2;
        if (state->operations.contains(id))
            continue;
        try {
            state->operations.emplace(id, std::make_shared<GuestDmaOperation>());
        } catch (const std::bad_alloc &) {
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        return id;
    }
    return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
}

EXPORT(int, sceKernelDmaOpAssign, SceInt32 opid, SceUInt32 dmac_id, SceUInt32 channel) {
    TRACY_FUNC(sceKernelDmaOpAssign, opid, dmac_id, channel);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;
    if (dmac_id != 0x13 || channel != 0)
        return RET_ERROR(dmac_id == 0x13 ? SCE_KERNEL_ERROR_INVALID_ARGUMENT : SCE_KERNEL_ERROR_NOT_IMPLEMENTED);

    const std::lock_guard lock(state->mutex);
    const auto found = state->operations.find(opid);
    if (found == state->operations.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    auto &operation = *found->second;
    if (operation.queued && !operation.completed)
        return RET_ERROR(SCE_KERNEL_ERROR_ALREADY_QUEUED);
    operation.assigned = true;
    operation.dmac_id = dmac_id;
    operation.channel = channel;
    return SCE_KERNEL_OK;
}

EXPORT(int, _DmaOpSetupDirect, SceInt32 opid, Ptr<const void> param_ptr, SceUInt32 flags) {
    TRACY_FUNC(_DmaOpSetupDirect, opid, param_ptr, flags);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;
    if (!param_ptr || (flags != 0x1 && flags != 0x11))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    GuestDmaOpDirectParam param{};
    if (!read_guest_memory(*mem, param_ptr.address(), &param, sizeof(param)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const std::lock_guard lock(state->mutex);
    const auto found = state->operations.find(opid);
    if (found == state->operations.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    auto &operation = *found->second;
    if (!operation.assigned)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_UNDER_CONTROL);
    if (operation.queued && !operation.completed)
        return RET_ERROR(SCE_KERNEL_ERROR_ALREADY_QUEUED);
    operation.param = param;
    operation.param_address = param_ptr.address();
    operation.setup = true;
    operation.queued = false;
    operation.completed = false;
    operation.completion_result = SCE_KERNEL_OK;
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDmaOpEnQueue, SceInt32 opid) {
    TRACY_FUNC(sceKernelDmaOpEnQueue, opid);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;

    std::shared_ptr<GuestDmaOperation> operation;
    {
        const std::lock_guard lock(state->mutex);
        const auto found = state->operations.find(opid);
        if (found == state->operations.end())
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        operation = found->second;
        if (!operation->assigned || !operation->setup)
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_SETUP);
        if (operation->queued)
            return RET_ERROR(operation->completed ? SCE_KERNEL_ERROR_TRANSFERRED : SCE_KERNEL_ERROR_ALREADY_QUEUED);
        operation->queued = true;
        operation->completed = false;
    }

    const int result = execute_dmac5_operation(emuenv, thread_id, *mem, *operation, export_name);
    {
        const std::lock_guard lock(state->mutex);
        operation->completion_result = result;
        operation->completed = true;
    }
    state->completion_cv.notify_all();
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDmaOpSync, SceInt32 opid, SceUInt32 sync_mode, SceUInt32 timeout, Ptr<Address> error_tag) {
    TRACY_FUNC(sceKernelDmaOpSync, opid, sync_mode, timeout, error_tag);
    static_cast<void>(timeout);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;
    if (sync_mode < 1 || sync_mode > 3)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    std::shared_ptr<GuestDmaOperation> operation;
    int result = SCE_KERNEL_OK;
    {
        std::unique_lock lock(state->mutex);
        const auto found = state->operations.find(opid);
        if (found == state->operations.end())
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        operation = found->second;
        if (!operation->queued)
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_SETUP);

        const auto completed = [&] { return operation->completed; };
        if (sync_mode == 1 && !completed())
            return 1;
        if (sync_mode == 2)
            state->completion_cv.wait(lock, completed);
        else if (sync_mode == 3
            && !state->completion_cv.wait_for(lock, std::chrono::microseconds(timeout), completed))
            return RET_ERROR(SCE_KERNEL_ERROR_WAIT_TIMEOUT);
        result = operation->completion_result;
    }

    const Address no_error_tag = 0;
    if (error_tag && !write_guest_memory(*mem, error_tag.address(), &no_error_tag, sizeof(no_error_tag)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

EXPORT(int, sceKernelDmaOpFree, SceInt32 opid) {
    TRACY_FUNC(sceKernelDmaOpFree, opid);
    std::shared_ptr<DmacManagerState> state;
    MemState *mem = nullptr;
    const int state_result = get_dmac_manager_state(emuenv, thread_id, state, mem, export_name);
    if (state_result < 0)
        return state_result;

    const std::lock_guard lock(state->mutex);
    const auto found = state->operations.find(opid);
    if (found == state->operations.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (found->second->queued && !found->second->completed)
        return RET_ERROR(SCE_KERNEL_ERROR_ALREADY_QUEUED);
    state->operations.erase(found);
    return SCE_KERNEL_OK;
}
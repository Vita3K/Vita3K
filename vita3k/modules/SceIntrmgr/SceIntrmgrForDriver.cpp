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
#include <mem/functions.h>
#include <module/module.h>

#include <mutex>
#include <unordered_map>

struct IntrRegisterOption {
    SceSize size;
    SceUInt32 num;
    Ptr<const void> handlers;
    SceUInt32 attr;
    SceUInt32 config;
};

struct IntrHandlerInfo {
    Address name;
    Address handler;
    Address arg;
    SceUInt32 type;
    SceUInt32 priority;
    SceUInt32 target;
};

struct IntrmgrState {
    std::mutex mutex;
    std::unordered_map<SceUInt32, IntrHandlerInfo> handlers;
};

static bool get_target_mask(SceUInt32 target, SceUInt32 &mask) {
    if (!target)
        return false;

    if (target & 0x000F0000) {
        if (target << 28)
            return false;
        mask = target >> 16;
    } else if (target << 28) {
        if (target & 0x80000000)
            return false;
        mask = target & 0xFF;
    } else {
        mask = target >> 16;
    }

    return mask && !(mask & ~0x0Fu);
}
EXPORT(SceInt32, ksceKernelRegisterIntrHandler, SceUInt32 intr_code, Ptr<const char> name, SceUInt32 type, Ptr<void> handler, Ptr<void> arg, SceUInt32 priority, SceUInt32 target, Ptr<const IntrRegisterOption> option_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (intr_code >= 256)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_INTRCODE);
    if (type & ~0x11u)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_INTRTYPE);
    if (!handler || !is_valid_addr_len(mem, handler.address() & ~Address{ 1 }, sizeof(uint16_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_HANDLER);
    if (priority & ~0xF0u)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_INTRPRIORITY);

    SceUInt32 target_mask = 0;
    if (!get_target_mask(target, target_mask))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_TARGET_CPU);

    if (option_ptr) {
        IntrRegisterOption option{};
        if (!read_guest_memory(mem, option_ptr.address(), &option, sizeof(option)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        if (option.size != sizeof(option))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_INTRPARAM);
        if ((option.attr & 1u) && ((option.config & ~2u) != 1u))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_INTRPARAM);
    }

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<IntrmgrState>();
    const std::lock_guard lock(state->mutex);
    if (state->handlers.contains(intr_code))
        return RET_ERROR(SCE_KERNEL_ERROR_FOUND_HANDLER);

    state->handlers.emplace(intr_code, IntrHandlerInfo{
                                           .name = name.address(),
                                           .handler = handler.address(),
                                           .arg = arg.address(),
                                           .type = type,
                                           .priority = priority,
                                           .target = target_mask,
                                       });
    LOG_WARN("ksceKernelRegisterIntrHandler: registered interrupt {} for process; interrupt delivery is not emulated", intr_code);
    return SCE_KERNEL_OK;
}

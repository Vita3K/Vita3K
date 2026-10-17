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

#include "SceSysrootForDriver.h"
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <modules/module_parent.h>
#include <util/tracy.h>

#include <limits>

TRACY_MODULE_NAME(SceSysrootForDriver);

static void set_current_syscall_frame_state(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 state) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return;

    MemState &mem = thread->cpu->mem;
    const Address control_block = thread->cpu->get_tpidrprw();
    constexpr Address control_block_frame_offset = 0x44;
    if (!control_block)
        return;
    if (control_block > std::numeric_limits<Address>::max() - control_block_frame_offset
        || !is_valid_addr_len(mem, control_block + control_block_frame_offset, sizeof(Address))) {
        LOG_ERROR("SceSysrootForDriver syscall-frame state: invalid thread control block {}", log_hex(control_block));
        return;
    }

    const auto *frame_slot = Ptr<const Address>(control_block + control_block_frame_offset).get(mem);
    if (!frame_slot) {
        LOG_ERROR("SceSysrootForDriver syscall-frame state: unreadable frame slot at {}", log_hex(control_block + control_block_frame_offset));
        return;
    }
    const Address frame = *frame_slot;
    constexpr Address frame_state_offset = 0x40;
    if (!frame)
        return;
    if (frame > std::numeric_limits<Address>::max() - frame_state_offset
        || !is_valid_addr_len(mem, frame + frame_state_offset, sizeof(SceUInt32))) {
        LOG_ERROR("SceSysrootForDriver syscall-frame state: invalid frame {}", log_hex(frame));
        return;
    }

    auto *frame_state = Ptr<SceUInt32>(frame + frame_state_offset).get(mem);
    if (!frame_state) {
        LOG_ERROR("SceSysrootForDriver syscall-frame state: unreadable state word at {}", log_hex(frame + frame_state_offset));
        return;
    }
    *frame_state = state;
}

EXPORT(SceUInt32, SceSysrootForDriver_8AA268D6, SceUInt32 capability) {
    TRACY_FUNC(SceSysrootForDriver_8AA268D6, capability);
    if (capability >= 32)
        return 0;

    // Default KBL hardware-dependent capability masks for Vita and DOLCE.
    constexpr SceUInt32 vita_capabilities = 0x604;
    constexpr SceUInt32 dolce_capabilities = 0x252;
    const SceUInt32 model_capabilities = emuenv.cfg.current_config.pstv_mode
        ? dolce_capabilities
        : vita_capabilities;
    return (model_capabilities >> capability) & 1;
}

EXPORT(int, sceKernelSysrootIsSafeMode) {
    TRACY_FUNC(sceKernelSysrootIsSafeMode);
    return 0;
}

EXPORT(SceUInt32, SceSysrootForDriver_55392965) {
    TRACY_FUNC(SceSysrootForDriver_55392965);
    return 0;
}

EXPORT(int, SceSysrootForDriver_B0E1FC67) {
    TRACY_FUNC(SceSysrootForDriver_B0E1FC67);
    return 0;
}

EXPORT(void, SceSysrootForDriver_2A5DBD38) {
    TRACY_FUNC(SceSysrootForDriver_2A5DBD38);
    set_current_syscall_frame_state(emuenv, thread_id, 3);
}

EXPORT(void, SceSysrootForDriver_2BE874EF, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_2BE874EF, callback);
    register_driver_callback(emuenv, thread_id, 0x2BE874EF, callback);
}

EXPORT(void, SceSysrootForDriver_3B19B06B, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_3B19B06B, callback);
    register_driver_callback(emuenv, thread_id, 0x3B19B06B, callback);
}

EXPORT(void, SceSysrootForDriver_70AD47A9, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_70AD47A9, callback);
    register_driver_callback(emuenv, thread_id, 0x70AD47A9, callback);
}

EXPORT(void, SceSysrootForDriver_9A8871F1, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_9A8871F1, callback);
    register_driver_callback(emuenv, thread_id, 0x9A8871F1, callback);
}

EXPORT(void, SceSysrootForDriver_E9B4221F, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_E9B4221F, callback);
    register_driver_callback(emuenv, thread_id, 0xE9B4221F, callback);
}

EXPORT(SceUInt32, SceSysrootForDriver_525B24C5) {
    TRACY_FUNC(SceSysrootForDriver_525B24C5);
    return 0;
}

EXPORT(SceUInt32, SceSysrootForDriver_4D98B15B) {
    TRACY_FUNC(SceSysrootForDriver_4D98B15B);
    return 0;
}

EXPORT(void, SceSysrootForDriver_6E0BC27C) {
    TRACY_FUNC(SceSysrootForDriver_6E0BC27C);
    set_current_syscall_frame_state(emuenv, thread_id, 2);
}

EXPORT(int, SceSysrootForDriver_A43599E9) {
    TRACY_FUNC(SceSysrootForDriver_A43599E9);
    return 0;
}

EXPORT(void, sceKernelSysrootDisableAutoClockDown) {
    TRACY_FUNC(sceKernelSysrootDisableAutoClockDown);
}

EXPORT(void, sceKernelSysrootEnableAutoClockDown) {
    TRACY_FUNC(sceKernelSysrootEnableAutoClockDown);
}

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
#include <kernel/types.h>
#include <mem/functions.h>
#include <util/tracy.h>

#include <atomic>

TRACY_MODULE_NAME(SceHid);

constexpr SceInt32 SCE_HID_ERROR_INVALID_PARAM = static_cast<SceInt32>(0x803B0001u);

struct HidKeyboardProcessState {
    std::atomic<SceInt32> intercept{ 0 };
};

EXPORT(int, sceHidConsumerControlEnumerate) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidConsumerControlRead) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidConsumerControlRegisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidConsumerControlRegisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidConsumerControlUnregisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidConsumerControlUnregisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerEnumerate) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerRead) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerRegisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerRegisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerUnregisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidControllerUnregisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardClear) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardEnumerate) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardGetIntercept, Ptr<SceInt32> intercept) {
    TRACY_FUNC(sceHidKeyboardGetIntercept, intercept);
    if (!intercept)
        return RET_ERROR(SCE_HID_ERROR_INVALID_PARAM);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, intercept.address(), sizeof(SceInt32)))
        return RET_ERROR(SCE_HID_ERROR_INVALID_PARAM);
    auto *output = intercept.get(mem);
    if (!output)
        return RET_ERROR(SCE_HID_ERROR_INVALID_PARAM);
    auto *store = emuenv.kernel.get_process_object_store(mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto state = store->get_or_create<HidKeyboardProcessState>();
    *output = state->intercept.load(std::memory_order_relaxed);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceHidKeyboardPeek) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardRead) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardRegisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardRegisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardSetIntercept, SceUInt32 enable) {
    TRACY_FUNC(sceHidKeyboardSetIntercept, enable);
    if (enable > 1)
        return RET_ERROR(SCE_HID_ERROR_INVALID_PARAM);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *store = emuenv.kernel.get_process_object_store(caller->cpu->mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    store->get_or_create<HidKeyboardProcessState>()->intercept.store(static_cast<SceInt32>(enable), std::memory_order_relaxed);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceHidKeyboardUnregisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidKeyboardUnregisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseEnumerate) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseRead) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseRegisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseRegisterReadHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseUnregisterEnumHintCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceHidMouseUnregisterReadHintCallback) {
    return UNIMPLEMENTED();
}

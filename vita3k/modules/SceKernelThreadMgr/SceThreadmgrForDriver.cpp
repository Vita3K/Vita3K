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

#include "../SceLibKernel/SceLibKernel.h"
#include "SceThreadmgr.h"
#include <module/module.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceThreadmgrForDriver);

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/lightweight.h>
#include <mem/functions.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

struct FastMutexWorkArea {
    Address next;
    Address prev;
    SceUID uid;
    Address queue;
    SceUInt32 lock;
    SceUInt32 spin_wait_count;
    SceInt32 lock_count;
    SceUID owner;
    SceInt32 ceiling_priority;
    SceUInt32 magic;
    std::array<SceUInt8, 0x18> reserved;
};

static_assert(sizeof(FastMutexWorkArea) == 0x40);

constexpr SceUInt32 fast_mutex_magic = 0xA35DB473;
constexpr SceUInt32 fast_mutex_attr_mask = 0x0000A00E;
constexpr SceUInt32 fast_mutex_attr_recursive = 0x2;
constexpr SceUInt32 fast_mutex_attr_ceiling = 0x4;
constexpr SceUInt32 fast_mutex_attr_locked = 0x8;

SceInt32 read_fast_mutex(MemState &mem, Ptr<void> work_area_ptr, FastMutexWorkArea &work_area) {
    if (!work_area_ptr || !read_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (work_area.magic != fast_mutex_magic)
        return SCE_KERNEL_ERROR_FAST_MUTEX_NOT_INITIALIZED;
    return SCE_KERNEL_OK;
}

SceInt32 translate_fast_mutex_error(SceInt32 result) {
    switch (static_cast<SceUInt32>(result)) {
    case SCE_KERNEL_ERROR_MUTEX_RECURSIVE:
        return SCE_KERNEL_ERROR_FAST_MUTEX_RECURSIVE;
    case SCE_KERNEL_ERROR_MUTEX_LOCK_OVF:
        return SCE_KERNEL_ERROR_FAST_MUTEX_LOCK_OVF;
    case SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN:
        return SCE_KERNEL_ERROR_FAST_MUTEX_FAILED_TO_OWN;
    case SCE_KERNEL_ERROR_MUTEX_NOT_OWNED:
    case SCE_KERNEL_ERROR_MUTEX_UNLOCK_UDF:
        return SCE_KERNEL_ERROR_FAST_MUTEX_NOT_OWNED;
    case SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID:
        return SCE_KERNEL_ERROR_UNKNOWN_FAST_MUTEX_ID;
    default:
        return result;
    }
}

} // namespace

EXPORT(int, ksceKernelCancelCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCancelMsgPipe) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCancelMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelChangeCurrentThreadAttr) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelChangeThreadCpuAffinityMask) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelChangeThreadPriority) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelChangeThreadSuspendStatus) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelClearEvent, SceUID event_id, SceUInt32 clear_pattern) {
    TRACY_FUNC(ksceKernelClearEvent, event_id, clear_pattern);
    return CALL_EXPORT(sceKernelClearEvent, event_id, clear_pattern);
}

EXPORT(SceInt32, ksceKernelClearEventFlag, SceUID evfId, SceUInt32 bitPattern) {
    TRACY_FUNC(ksceKernelClearEventFlag, evfId, bitPattern);
    return CALL_EXPORT(sceKernelClearEventFlag, evfId, bitPattern);
}

EXPORT(int, ksceKernelCreateCallback) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, ksceKernelCreateCond, Ptr<const char> name_ptr, SceUInt32 attr, SceUID mutex_id, Ptr<const SceKernelCondOptParam> opt_ptr) {
    TRACY_FUNC(ksceKernelCreateCond, name_ptr, attr, mutex_id, opt_ptr);
    return CALL_EXPORT(_sceKernelCreateCond, name_ptr, attr, mutex_id, opt_ptr);
}

EXPORT(SceUID, ksceKernelCreateEventFlag, Ptr<const char> name_ptr, SceUInt32 attr, SceUInt32 init_pattern, Ptr<const SceKernelEventFlagOptParam> opt_ptr) {
    TRACY_FUNC(ksceKernelCreateEventFlag, name_ptr, attr, init_pattern, opt_ptr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    const bool secondary = !emuenv.kernel.is_primary_address_space(mem);
    std::string copied_name;
    const char *name = nullptr;
    SceKernelEventFlagOptParam copied_options{};
    if (secondary) {
        if (!threadmgr::copy_lw_mutex_name(mem, name_ptr, copied_name))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        name = copied_name.c_str();
        if (opt_ptr) {
            if (!threadmgr::copy_sync_guest_bytes(mem, opt_ptr.address(), &copied_options, sizeof(copied_options), false))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        }
    } else {
        name = name_ptr.get(mem);
    }
    constexpr SceUInt32 kernel_only_attr = 0x00008000;
    const bool is_registry_mgr = name && std::string_view(name) == "SceRegMgr";
    const Address lr = caller->cpu->get_lr();
    const auto caller_module = emuenv.kernel.find_module_by_addr(mem, lr);
    const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
    const SceKernelEventFlagOptParam *options = nullptr;
    if (opt_ptr) {
        if (secondary)
            options = &copied_options;
        else
            options = opt_ptr.get(mem);
        if (!options)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if ((attr & SCE_KERNEL_ATTR_OPENABLE) && strnlen(name, SCE_UID_NAMELEN + 1) > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    if (const SceInt32 error = EventFlag::check_create(attr & ~kernel_only_attr, options)) {
        if (is_registry_mgr)
            LOG_WARN("SceRegMgr driver event flag creation failed: {} for thread {} process {} caller {} LR {}", log_hex(error),
                thread_id, process_id, caller_module ? caller_module->info.module_name : "<unknown>", log_hex(lr));
        return RET_ERROR(error);
    }

    const auto event = Ref<EventFlag>::make(attr, name, init_pattern);
    const SceUID result = emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
    if (is_registry_mgr)
        LOG_WARN("SceRegMgr driver event flag creation returned {} for thread {} process {} caller {} LR {}", log_hex(result),
            thread_id, process_id, caller_module ? caller_module->info.module_name : "<unknown>", log_hex(lr));
    return result;
}

EXPORT(int, ksceKernelCreateMsgPipe) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateMutex, Ptr<const char> name_ptr, SceUInt attr, int init_count, Ptr<const SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(ksceKernelCreateMutex, name_ptr, attr, init_count, opt_param);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const bool secondary = !emuenv.kernel.is_primary_address_space(mem);
    std::string copied_name;
    const char *name = nullptr;
    SceKernelMutexOptParam copied_options{};
    const SceKernelMutexOptParam *options = nullptr;
    if (secondary) {
        if (!threadmgr::copy_lw_mutex_name(mem, name_ptr, copied_name))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        name = copied_name.c_str();
        if (opt_param) {
            if (!threadmgr::copy_sync_guest_bytes(mem, opt_param.address(), &copied_options, sizeof(copied_options), false))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
            options = &copied_options;
        }
    } else {
        name = name_ptr.get(mem);
        options = opt_param.get(mem);
    }
    const bool is_registry_mgr = name && std::string_view(name) == "SceRegMgr";
    const Address lr = caller->cpu->get_lr();
    const auto caller_module = emuenv.kernel.find_module_by_addr(mem, lr);
    const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
    // Kernel modules use attributes games can't, like 0x8000 for SceSysmodule's mutex
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // An openable mutex can't have a name it would be cut to, like one from an app
    if ((attr & SCE_KERNEL_ATTR_OPENABLE) && strnlen(name, SCE_UID_NAMELEN + 1) > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    if (const SceInt32 error = Mutex::check_create(attr, init_count, options, true)) {
        if (is_registry_mgr)
            LOG_WARN("SceRegMgr driver mutex creation failed: {} for thread {} process {} caller {} LR {}", log_hex(error),
                thread_id, process_id, caller_module ? caller_module->info.module_name : "<unknown>", log_hex(lr));
        return RET_ERROR(error);
    }

    // The ceilings of kernel mutexes aren't applied
    const auto mutex = Ref<HeavyMutex>::make(attr, uid_name(name), init_count, caller, SCE_KERNEL_LOWEST_PRIORITY_KERNEL, secondary ? &mem : nullptr);
    const SceUID uid = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    if (uid < 0)
        mutex->release_if_owned_by(*caller);
    LOG_DEBUG("Created driver mutex '{}' with UID {} for thread {}", name, log_hex(uid), thread_id);
    if (is_registry_mgr)
        LOG_WARN("SceRegMgr driver mutex creation returned {} for thread {} process {} caller {} LR {}", log_hex(uid),
            thread_id, process_id, caller_module ? caller_module->info.module_name : "<unknown>", log_hex(lr));
    return uid;
}

EXPORT(SceUID, ksceKernelCreateSema, Ptr<const char> name_ptr, SceUInt attr, int init_value, int max_value, Ptr<SceKernelSemaOptParam> opt_ptr) {
    TRACY_FUNC(ksceKernelCreateSema, name_ptr, attr, init_value, max_value, opt_ptr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    const bool secondary = !emuenv.kernel.is_primary_address_space(mem);
    std::string copied_name;
    const char *name = nullptr;
    if (secondary) {
        if (!threadmgr::copy_lw_mutex_name(mem, name_ptr, copied_name))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        name = copied_name.c_str();
    } else {
        name = name_ptr.get(mem);
    }
    constexpr SceUInt kernel_only_attr = 0x00008000;
    const SceKernelSemaOptParam *options = opt_ptr.get(mem);
    if (opt_ptr && !options)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if ((attr & SCE_KERNEL_ATTR_OPENABLE) && strnlen(name, SCE_UID_NAMELEN + 1) > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    if (const SceInt32 error = Semaphore::check_create(attr & ~kernel_only_attr, init_value, max_value, options))
        return RET_ERROR(error);

    const auto semaphore = Ref<Semaphore>::make(attr, name, init_value, max_value, secondary ? &mem : nullptr, thread_id);
    return emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
}

EXPORT(int, ksceKernelCreateSimpleEvent) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, ksceKernelCreateThread, Ptr<const char> name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize, SceUInt attr, int cpuAffinityMask, Ptr<void> pOptParam) {
    if (stackSize == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(caller->cpu->mem, name, 0, name_copy))
        return RET_ERROR(error);
    const auto thread = emuenv.kernel.create_thread(caller->cpu->mem, name_copy.data(), entry.cast<void>(), initPriority, cpuAffinityMask, stackSize, 0);
    if (!thread)
        return RET_ERROR(thread.error());
    return (*thread)->id;
}

EXPORT(int, ksceKernelDeleteCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelDeleteCond) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelDeleteEventFlag, SceUID event_id) {
    TRACY_FUNC(ksceKernelDeleteEventFlag, event_id);
    if (!emuenv.kernel.objects.remove_event_flag_reference(event_id, thread_id, false, true))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return 0;
}

EXPORT(int, ksceKernelDeleteFastMutex, Ptr<void> work_area_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    FastMutexWorkArea work_area{};
    if (const SceInt32 error = read_fast_mutex(mem, work_area_ptr, work_area))
        return RET_ERROR(error);
    if (work_area.lock_count > 0 || work_area.owner != 0)
        return RET_ERROR(SCE_KERNEL_ERROR_FAST_MUTEX_OWNED);

    const SceInt32 result = CALL_EXPORT(sceKernelDeleteMutex, work_area.uid);
    if (result != SCE_KERNEL_OK)
        return RET_ERROR(translate_fast_mutex_error(result));

    const FastMutexWorkArea empty{};
    if (!write_guest_memory(mem, work_area_ptr.address(), &empty, sizeof(empty)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelDeleteMsgPipe) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelDeleteMutex, SceUID mutex_id) {
    TRACY_FUNC(ksceKernelDeleteMutex, mutex_id);
    return CALL_EXPORT(sceKernelDeleteMutex, mutex_id);
}

EXPORT(int, ksceKernelDeleteSema) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelDeleteThread) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, ksceKernelEnqueueWorkQueue, SceUID work_queue_id, Ptr<const char> name_ptr, Ptr<void> entry, Ptr<void> arg) {
    TRACY_FUNC(ksceKernelEnqueueWorkQueue, work_queue_id, name_ptr, entry, arg);
    constexpr SceUID global_work_queue_id = 0x10023;
    if (work_queue_id != global_work_queue_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_WORK_QUEUE_ID);

    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const char *name = name_ptr.get(caller->cpu->mem);
    if (!name || !entry || !entry.get(caller->cpu->mem))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const std::string copied_name(name);
    const ThreadStatePtr task_thread = emuenv.kernel.create_thread_from_caller(caller, copied_name.c_str(), entry.cast<void>(), 0xBF,
        SCE_KERNEL_CPU_MASK_SYSTEM, 0x2000, 0);
    if (!task_thread)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    task_thread->set_startup_callback([entry, arg](ThreadState &task_thread) {
        const std::optional<uint32_t> result = task_thread.call_guest(entry.address(), { arg.address() });
        if (!result)
            LOG_ERROR("Work queue task {} did not return", task_thread.id);
        task_thread.exit_delete(result ? static_cast<SceInt32>(*result) : SCE_KERNEL_ERROR_ERROR);
    });
    const SceInt32 start_result = task_thread->start(0, Ptr<void>{});
    if (start_result != SCE_KERNEL_OK) {
        task_thread->remove();
        return RET_ERROR(start_result);
    }
    return task_thread->id;
}

EXPORT(int, ksceKernelGetCallbackCount, SceUID callbackId) {
    TRACY_FUNC(ksceKernelGetCallbackCount, callbackId);
    return CALL_EXPORT(sceKernelGetCallbackCount, callbackId);
}

EXPORT(int, ksceKernelGetMutexInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessIdFromTLS) {
    return UNIMPLEMENTED();
}

EXPORT(SceUInt32, ksceKernelGetSystemTimeLow) {
    TRACY_FUNC(ksceKernelGetSystemTimeLow);
    return static_cast<SceUInt32>(CALL_EXPORT(sceKernelGetSystemTimeWide));
}

EXPORT(int, ksceKernelGetTLSAddr) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadCpuAffinityMask) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadCpuRegisters) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadCurrentPriority) {
    TRACY_FUNC(ksceKernelGetThreadCurrentPriority);
    return emuenv.kernel.get_thread(thread_id)->get_priority();
}

EXPORT(int, ksceKernelGetThreadId) {
    TRACY_FUNC(ksceKernelGetThreadId);
    return thread_id;
}

EXPORT(int, ksceKernelGetThreadIdList) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadStackFreeSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetThreadTLSAddr) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelGetThreadmgrUIDClass, SceUID uid) {
    TRACY_FUNC(ksceKernelGetThreadmgrUIDClass, uid);
    return CALL_EXPORT(sceKernelGetThreadmgrUIDClass, uid);
}

EXPORT(int, ksceKernelGetTimerBaseWide) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetTimerTimeWide) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelInitializeFastMutex, Ptr<void> work_area_ptr, Ptr<const char> name_ptr, SceUInt32 attr, Ptr<void> opt_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    if (!work_area_ptr || !is_valid_addr_len(mem, work_area_ptr.address(), sizeof(FastMutexWorkArea)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (attr & ~fast_mutex_attr_mask)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);

    FastMutexWorkArea work_area{};
    if (!read_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (work_area.magic == fast_mutex_magic)
        return RET_ERROR(SCE_KERNEL_ERROR_FAST_MUTEX_ALREADY_INITIALIZED);

    SceKernelMutexOptParam options{};
    const SceKernelMutexOptParam *options_ptr = nullptr;
    if (opt_ptr) {
        if (!read_guest_memory(mem, opt_ptr.address(), &options.size, sizeof(options.size)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        if (options.size > sizeof(options))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
        if ((attr & fast_mutex_attr_ceiling) && !read_guest_memory(mem, opt_ptr.address(), &options, sizeof(options)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        options_ptr = &options;
    }

    const char *name = name_ptr ? name_ptr.get(mem) : nullptr;
    if (name_ptr && !name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceUInt32 mutex_attr = 0;
    if (attr & fast_mutex_attr_recursive)
        mutex_attr |= SCE_KERNEL_MUTEX_ATTR_RECURSIVE;
    if (attr & fast_mutex_attr_ceiling)
        mutex_attr |= SCE_KERNEL_MUTEX_ATTR_CEILING;
    const SceInt32 initial_count = (attr & fast_mutex_attr_locked) ? 1 : 0;

    int ceiling_priority = SCE_KERNEL_LOWEST_PRIORITY_KERNEL;
    if (attr & fast_mutex_attr_ceiling) {
        ceiling_priority = options.ceilingPriority;
        if (ceiling_priority == 0)
            ceiling_priority = caller->get_priority();
        if (ceiling_priority < SCE_KERNEL_HIGHEST_PRIORITY_USER || ceiling_priority > SCE_KERNEL_LOWEST_PRIORITY_USER)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    }

    if (const SceInt32 error = Mutex::check_create(mutex_attr, initial_count, options_ptr, true))
        return RET_ERROR(error);

    const bool secondary = !emuenv.kernel.is_primary_address_space(mem);
    const auto mutex = Ref<HeavyMutex>::make(mutex_attr, name ? uid_name(name) : std::string_view{}, initial_count, caller, ceiling_priority, secondary ? &mem : nullptr);
    work_area = FastMutexWorkArea{};
    work_area.next = work_area_ptr.address();
    work_area.prev = work_area_ptr.address();
    work_area.uid = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    if (work_area.uid < 0) {
        mutex->release_if_owned_by(*caller);
        return RET_ERROR(work_area.uid);
    }
    work_area.lock_count = initial_count;
    work_area.owner = initial_count ? caller->id : 0;
    work_area.ceiling_priority = ceiling_priority;
    work_area.magic = fast_mutex_magic;
    if (!write_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area))) {
        CALL_EXPORT(sceKernelDeleteMutex, work_area.uid);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelLockFastMutex, Ptr<void> work_area_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    FastMutexWorkArea work_area{};
    if (const SceInt32 error = read_fast_mutex(mem, work_area_ptr, work_area))
        return RET_ERROR(error);
    const auto mutex = emuenv.kernel.objects.find<HeavyMutex>(work_area.uid);
    if (!mutex || (mutex->address_space && mutex->address_space != &mem))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_FAST_MUTEX_ID);

    const SceInt32 result = mutex->acquire(*caller, 1, nullptr, false);
    if (result != SCE_KERNEL_OK)
        return RET_ERROR(translate_fast_mutex_error(result));

    ++work_area.lock_count;
    work_area.owner = caller->id;
    if (!write_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area))) {
        mutex->release(*caller, 1);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(ksceKernelLockMutex, mutexid, lock_count, timeout);
    return CALL_EXPORT(_sceKernelLockMutex, mutexid, lock_count, timeout);
}

EXPORT(int, ksceKernelLockMutexCB_089) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelNotifyCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelPollEventFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelPollSema) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelPulseEvent) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelPulseEventWithNotifyCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelReceiveMsgPipeVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelReceiveMsgPipeVectorCB) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelRegisterCallbackToEvent, SceUID eventId, SceUID callbackId, SceUInt32 notifyId) {
    TRACY_FUNC(ksceKernelRegisterCallbackToEvent, eventId, callbackId, notifyId);
    const CallbackRef callback = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!callback)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const EventRef event = ref_cast<Event>(emuenv.kernel.objects.find(eventId));
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->register_callback(emuenv.kernel, callback, static_cast<SceUID>(notifyId));
}

EXPORT(int, ksceKernelRegisterTimer) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelRunWithStack, SceSize stack_size, Ptr<void> function_ptr, Ptr<void> argument_ptr) {
    TRACY_FUNC(ksceKernelRunWithStack, stack_size, function_ptr, argument_ptr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (stack_size < 0x200)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);

    const uint64_t rounded_size_64 = (uint64_t(stack_size) + STANDARD_PAGE_SIZE - 1) & ~uint64_t(STANDARD_PAGE_SIZE - 1);
    if (rounded_size_64 > std::numeric_limits<SceSize>::max())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);
    const SceSize rounded_size = static_cast<SceSize>(rounded_size_64);
    const Address function_address = function_ptr.address() & ~Address{ 1 };
    MemState &mem = caller->cpu->mem;
    if (!function_ptr || !is_valid_addr_len(mem, function_address, sizeof(uint16_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::optional<uint32_t> result;
    const int free_stack_size = caller->stack_free_size();
    if (free_stack_size >= 0 && static_cast<uint32_t>(free_stack_size) >= rounded_size) {
        result = caller->call_guest(function_ptr.address(), { argument_ptr.address() });
    } else {
        Block extended_stack = alloc_block(mem, rounded_size, "SceExt");
        if (!extended_stack.get())
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

        const auto saved_context = caller->cpu->get_context();
        auto extended_context = saved_context;
        extended_context.set_sp((extended_stack.get() + rounded_size) & ~Address{ 7 });
        caller->cpu->set_context(extended_context);
        result = caller->call_guest(function_ptr.address(), { argument_ptr.address() });
        caller->cpu->set_context(saved_context);
    }
    if (!result)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    return static_cast<SceInt32>(*result);
}

EXPORT(int, ksceKernelSendMsgPipeVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSetEvent) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelSetEventFlag, SceUID event_id, SceUInt32 bit_pattern) {
    TRACY_FUNC(ksceKernelSetEventFlag, event_id, bit_pattern);
    const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->set(bit_pattern);
}

EXPORT(int, ksceKernelSetPermission, SceInt32 permission) {
    TRACY_FUNC(ksceKernelSetPermission, permission);
    if (permission < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    return thread->change_permission(permission);
}

EXPORT(int, ksceKernelSetProcessId) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSetTimerTimeWide) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSignalCond) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSignalCondAll) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSignalCondTo) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelSignalSema, SceUID sema_id, SceInt32 signal) {
    TRACY_FUNC(ksceKernelSignalSema, sema_id, signal);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const SemaphoreRef semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, sema_id);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return semaphore->signal(signal);
}

EXPORT(int, ksceKernelStartThread, SceUID thid, SceSize arglen, Ptr<void> argp) {
    return CALL_EXPORT(_sceKernelStartThread, thid, arglen, argp);
}

EXPORT(int, ksceKernelStartTimer) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelStopTimer) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelTryLockFastMutex, Ptr<void> work_area_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    FastMutexWorkArea work_area{};
    if (const SceInt32 error = read_fast_mutex(mem, work_area_ptr, work_area))
        return RET_ERROR(error);
    const auto mutex = emuenv.kernel.objects.find<HeavyMutex>(work_area.uid);
    if (!mutex || (mutex->address_space && mutex->address_space != &mem))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_FAST_MUTEX_ID);

    const SceInt32 result = mutex->try_acquire(*caller, 1);
    if (result != SCE_KERNEL_OK)
        return RET_ERROR(translate_fast_mutex_error(result));

    ++work_area.lock_count;
    work_area.owner = caller->id;
    if (!write_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area))) {
        mutex->release(*caller, 1);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelTryLockMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelTryLockReadRWLock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelTryLockWriteRWLock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelTryReceiveMsgPipeVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelTrySendMsgPipeVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelUnlockFastMutex, Ptr<void> work_area_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    FastMutexWorkArea work_area{};
    if (const SceInt32 error = read_fast_mutex(mem, work_area_ptr, work_area))
        return RET_ERROR(error);
    const auto mutex = emuenv.kernel.objects.find<HeavyMutex>(work_area.uid);
    if (!mutex || (mutex->address_space && mutex->address_space != &mem))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_FAST_MUTEX_ID);
    if (work_area.owner != caller->id || work_area.lock_count <= 0)
        return RET_ERROR(SCE_KERNEL_ERROR_FAST_MUTEX_NOT_OWNED);

    --work_area.lock_count;
    if (work_area.lock_count == 0)
        work_area.owner = 0;
    if (!write_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const SceInt32 result = mutex->release(*caller, 1);
    if (result != SCE_KERNEL_OK) {
        ++work_area.lock_count;
        work_area.owner = caller->id;
        write_guest_memory(mem, work_area_ptr.address(), &work_area, sizeof(work_area));
        return RET_ERROR(translate_fast_mutex_error(result));
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelFinalizeFastMutex, Ptr<void> work_area_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

    MemState &mem = caller->cpu->mem;
    FastMutexWorkArea work_area{};
    if (const SceInt32 error = read_fast_mutex(mem, work_area_ptr, work_area))
        return RET_ERROR(error);
    if (work_area.lock_count > 0 || work_area.owner != 0)
        return RET_ERROR(SCE_KERNEL_ERROR_FAST_MUTEX_OWNED);

    const SceInt32 result = CALL_EXPORT(sceKernelDeleteMutex, work_area.uid);
    if (result != SCE_KERNEL_OK)
        return RET_ERROR(translate_fast_mutex_error(result));

    const FastMutexWorkArea empty{};
    if (!write_guest_memory(mem, work_area_ptr.address(), &empty, sizeof(empty)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelUnlockMutex, SceUID mutexid, int unlock_count) {
    TRACY_FUNC(ksceKernelUnlockMutex, mutexid, unlock_count);
    return CALL_EXPORT(sceKernelUnlockMutex, mutexid, unlock_count);
}

EXPORT(int, ksceKernelUnlockReadRWLock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelUnlockWriteRWLock) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelUnregisterCallbackFromEvent, SceUID eventId, SceUID callbackId) {
    TRACY_FUNC(ksceKernelUnregisterCallbackFromEvent, eventId, callbackId);
    const EventRef event = ref_cast<Event>(emuenv.kernel.objects.find(eventId));
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->unregister_callback(callbackId);
}

EXPORT(SceInt32, ksceKernelUnregisterCallbackFromEventAll, SceUID eventId) {
    TRACY_FUNC(ksceKernelUnregisterCallbackFromEventAll, eventId);
    const EventRef event = ref_cast<Event>(emuenv.kernel.objects.find(eventId));
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->unregister_callbacks();
}

EXPORT(int, ksceKernelWaitCond) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelWaitEvent) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelWaitEventCB) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelWaitEventFlag, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 wait_mode, Ptr<SceUInt32> result_pattern, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(ksceKernelWaitEventFlag, event_id, bit_pattern, wait_mode, result_pattern, timeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    SceUInt32 bits = 0;
    SceUInt32 time_left = 0;
    if (timeout && !threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &time_left, sizeof(time_left), false))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    const SceInt32 result = event->wait(*caller, bit_pattern, wait_mode,
        result_pattern ? &bits : nullptr, timeout ? &time_left : nullptr, false);

    if (result_pattern && !threadmgr::copy_sync_guest_bytes(mem, result_pattern.address(), &bits, sizeof(bits), true))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (timeout && !threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &time_left, sizeof(time_left), true))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, ksceKernelWaitEventFlagCB) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelWaitSema, SceUID sema_id, SceInt32 need_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(ksceKernelWaitSema, sema_id, need_count, timeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    SceUInt32 time_left = 0;
    if (timeout && !threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &time_left, sizeof(time_left), false))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const SemaphoreRef semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, sema_id);
    if (!semaphore) {
        const Address lr = caller->cpu->get_lr();
        const auto mod = emuenv.kernel.find_module_by_addr(mem, lr);
        const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
        LOG_ERROR("ksceKernelWaitSema: unknown semaphore {} (need_count {}) for thread '{}' ({}) process {}, PC {}, LR {}, module {} at '{}'",
            log_hex(sema_id), need_count, caller->name, thread_id, process_id, log_hex(caller->cpu->get_pc()), log_hex(lr),
            mod ? mod->info.module_name : "<unknown>", mod ? mod->info.path : "<unknown>");
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    }
    const SceInt32 result = semaphore->wait(*caller, need_count, timeout ? &time_left : nullptr, false);

    if (timeout && !threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &time_left, sizeof(time_left), true))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, ksceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    return CALL_EXPORT(_sceKernelWaitThreadEnd, thid, stat, timeout);
}

EXPORT(int, ksceKernelWaitThreadEndCB) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceThreadmgrForDriver_20C228E4) {
    TRACY_FUNC(SceThreadmgrForDriver_20C228E4);
    // Vita3K does not model this internal thread-context flag; bit 15 remains clear.
    return 0;
}

EXPORT(int, SceThreadmgrForDriver_332E127C) {
    TRACY_FUNC(SceThreadmgrForDriver_332E127C);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    return thread->get_permission();
}

EXPORT(int, SceThreadmgrForDriver_5311CFB5, Ptr<void> hook, Address argument) {
    TRACY_FUNC(SceThreadmgrForDriver_5311CFB5, hook, argument);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    emuenv.kernel.set_process_debug_suspend_hook(caller->cpu->mem, hook.address(), argument);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, SceThreadmgrForDriver_36F8E58A, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(SceThreadmgrForDriver_36F8E58A, events, count, mode, results, timeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!events || !count || count > SCE_KERNEL_MULTIPLE_EVENTS_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (mode != SCE_KERNEL_EVENT_WAIT_MODE_OR && mode != SCE_KERNEL_EVENT_WAIT_MODE_AND)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MODE);

    MemState &mem = caller->cpu->mem;
    std::vector<SceKernelWaitEvent> wait_events(count);
    const auto events_size = static_cast<SceUInt32>(count * sizeof(SceKernelWaitEvent));
    if (!threadmgr::copy_sync_guest_bytes(mem, events.address(), wait_events.data(), events_size, false))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    std::vector<SceKernelResultEvent> checked_results(count);
    const auto results_size = static_cast<SceUInt32>(count * sizeof(SceKernelResultEvent));
    if (results && !threadmgr::copy_sync_guest_bytes(mem, results.address(), checked_results.data(), results_size, false))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::vector<SceKernelResultEvent> event_results(count);

    SceUInt32 initial_timeout = 0;
    if (timeout && !threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &initial_timeout, sizeof(initial_timeout), false))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    std::vector<SimpleEventRef> kernel_events;
    kernel_events.reserve(count);
    for (const SceKernelWaitEvent &wait_event : wait_events) {
        if (!wait_event.eventPattern)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        const SimpleEventRef event = emuenv.kernel.objects.find<SimpleEvent>(wait_event.eventId);
        if (!event)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
        kernel_events.push_back(event);
    }

    const auto start = std::chrono::steady_clock::now();
    SceInt32 result_count = 0;
    SceInt32 wait_result = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    SceUInt32 time_left = initial_timeout;
    for (;;) {
        std::vector<SceUInt32> current_patterns(count);
        bool all_ready = true;
        for (size_t i = 0; i < kernel_events.size(); ++i) {
            const SceInt32 pattern_result = kernel_events[i]->get_pattern(current_patterns[i]);
            if (pattern_result != SCE_KERNEL_OK)
                return pattern_result;
            if (!(current_patterns[i] & wait_events[i].eventPattern))
                all_ready = false;
        }

        if ((mode == SCE_KERNEL_EVENT_WAIT_MODE_AND && all_ready) || mode == SCE_KERNEL_EVENT_WAIT_MODE_OR) {
            for (size_t i = 0; i < kernel_events.size(); ++i) {
                SceUInt32 result_pattern = 0;
                SceUInt64 user_data = 0;
                const SceInt32 poll_result = kernel_events[i]->poll(wait_events[i].eventPattern, &result_pattern, &user_data);
                if (poll_result == SCE_KERNEL_ERROR_EVENT_COND)
                    continue;
                if (poll_result != SCE_KERNEL_OK)
                    return poll_result;
                if (results)
                    event_results[result_count] = { wait_events[i].eventId, SCE_KERNEL_OK, result_pattern, 0, user_data };
                ++result_count;
            }
            if ((mode == SCE_KERNEL_EVENT_WAIT_MODE_OR && result_count) || (mode == SCE_KERNEL_EVENT_WAIT_MODE_AND && result_count == static_cast<SceInt32>(count))) {
                wait_result = result_count;
                break;
            }
            result_count = 0;
        }

        if (caller->is_exiting()) {
            wait_result = SCE_KERNEL_ERROR_THREAD_STOPPED;
            break;
        }
        if (timeout) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            if (elapsed >= initial_timeout)
                break;
            time_left = initial_timeout - static_cast<SceUInt32>(elapsed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (results && !threadmgr::copy_sync_guest_bytes(mem, results.address(), event_results.data(), results_size, true))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (timeout) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        time_left = elapsed >= initial_timeout ? 0 : initial_timeout - static_cast<SceUInt32>(elapsed);
        if (!threadmgr::copy_sync_guest_bytes(mem, timeout.address(), &time_left, sizeof(time_left), true))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return wait_result;
}

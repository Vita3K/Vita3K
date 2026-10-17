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

#include "SceThreadmgr.h"
#include "lightweight.h"
#include "thread_delay.h"
#include "thread_end.h"
#include "thread_info.h"
#include <modules/module_parent.h>

#include <cpu/state.h>
#include <io/state.h>
#include <kernel/callback.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/sysmem_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <packages/functions.h>

#include <array>
#include <chrono>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceThreadmgr);

inline static uint64_t get_current_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::high_resolution_clock::now().time_since_epoch())
        .count();
}

using threadmgr::write_info;

static int copy_guest_string(const MemState &mem, Ptr<const char> str, std::span<char> out);

static TimerPtr find_process_timer(EmuEnvState &emuenv, SceUID thread_id, SceUID timer_id) {
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return {};
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_id);
    if (!timer || (timer->creator_process_id != *process_id && !(timer->attr & SCE_KERNEL_ATTR_OPENABLE)))
        return {};
    return timer;
}

// Finds a simple event, timer, or message pipe, which all expose event bits.
static EventPtr find_event(EmuEnvState &emuenv, SceUID thread_id, SceUID event_id) {
    if (SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(event_id))
        return event;
    if (MsgPipePtr pipe = emuenv.kernel.objects.find<MsgPipe>(event_id))
        return pipe;
    return find_process_timer(emuenv, thread_id, event_id);
}

// Waits on a simple event, timer, or message pipe, which all expose event bits.
static SceInt32 wait_event(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout, bool callbacks) {
    // The wait writes to local copies that go to the guest when it returns, so callbacks that run
    // during the wait still see the old values. Outputs the wait doesn't write are 0.
    SceUInt32 pattern = 0;
    SceUInt64 data = 0;
    SceUInt32 *const pattern_copy = result_pattern ? &pattern : nullptr;
    SceUInt64 *const data_copy = user_data ? &data : nullptr;
    SceUInt32 time_left = timeout ? *timeout : 0;
    SceUInt32 *const timeout_copy = timeout ? &time_left : nullptr;
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    SceInt32 result;
    if (const SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(event_id))
        result = event->wait(thread, bit_pattern, pattern_copy, data_copy, timeout_copy, callbacks);
    else if (const TimerPtr timer = find_process_timer(emuenv, thread_id, event_id))
        result = timer->wait(thread, bit_pattern, pattern_copy, data_copy, timeout_copy, callbacks);
    else if (const MsgPipePtr pipe = emuenv.kernel.objects.find<MsgPipe>(event_id))
        result = pipe->wait_event(thread, bit_pattern, pattern_copy, data_copy, timeout_copy, callbacks);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (result_pattern)
        *result_pattern = pattern;
    if (user_data)
        *user_data = data;
    if (timeout)
        *timeout = time_left;
    return result;
}

static bool uses_legacy_event_flag_uid_rules(EmuEnvState &emuenv, MemState &mem) {
    const SceProcessParam *param = emuenv.kernel.get_process_param(mem).get(mem);
    return param && param->magic == '2PSP' && param->version != 0 && event_flag_legacy_uid_rules(param->fw_version);
}

// Waits on an event flag.
static SceInt32 wait_event_flag(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID evf_id, SceUInt32 bit_pattern, SceUInt32 wait_mode, SceUInt32 *out_bits, SceUInt32 *timeout, bool callbacks) {
    // The wait writes to local copies that go to the guest when it returns, also when it fails, so
    // callbacks that run during the wait still see the old values. Out bits the wait doesn't write
    // read 0.
    SceUInt32 bits = 0;
    SceUInt32 time_left = timeout ? *timeout : 0;
    SceInt32 result;
    if (const EventFlagPtr event = emuenv.kernel.objects.find<EventFlag>(evf_id))
        result = event->wait(emuenv.kernel.get_thread(thread_id), bit_pattern, wait_mode, out_bits ? &bits : nullptr, timeout ? &time_left : nullptr, callbacks);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    if (out_bits)
        *out_bits = bits;
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(int, __sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, const char *name, unsigned int attr, Ptr<SceKernelCreateLwMutex_opt> opt) {
    TRACY_FUNC(__sceKernelCreateLwMutex, workarea, name, attr, opt);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, workarea.address(), sizeof(SceKernelLwMutexWork))
        || !opt || !is_valid_addr_len(mem, opt.address(), sizeof(SceKernelCreateLwMutex_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceKernelCreateLwMutex_opt *options = opt.get(mem);
    const Ptr<SceKernelLwMutexOptParam> opt_param = options->opt_param;
    if (opt_param && !is_valid_addr(mem, opt_param.address()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int init_count = options->init_count;
    if (const SceInt32 error = Mutex::check_create(name, attr, init_count, nullptr, false))
        return RET_ERROR(error);

    const auto mutex = std::make_shared<LwMutex>(attr, name, init_count, thread, SCE_KERNEL_LOWEST_PRIORITY_KERNEL, workarea);
    const SceUID uid = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    SceKernelLwMutexWork *workarea_mem = workarea.get(mem);
    *workarea_mem = {};
    workarea_mem->lockCount = init_count;
    if (workarea_mem->lockCount)
        workarea_mem->owner = thread_id;
    workarea_mem->attr = attr;
    workarea_mem->uid = uid;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelCancelEvent, SceUID eventId, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelEvent, eventId, pNumWaitThreads);
    const EventPtr event = find_event(emuenv, thread_id, eventId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    const SceInt32 result = event->cancel(pNumWaitThreads);
    // A timer deleted since the lookup is reported like the other event functions do
    return result == SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID ? SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID : result;
}

EXPORT(SceInt32, _sceKernelCancelEventFlag, SceUID event_id, SceUInt pattern, Ptr<SceUInt32> num_wait_thread) {
    TRACY_FUNC(_sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
    const EventFlagPtr event = emuenv.kernel.objects.find<EventFlag>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceUInt32 *num_wait_threads = num_wait_thread.get(caller->cpu->mem);
    if (num_wait_thread && !num_wait_threads)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return event->cancel(pattern, num_wait_threads);
}

EXPORT(SceInt32, _sceKernelCancelEventWithSetPattern, SceUID eventId, SceUInt32 setPattern, Ptr<SceKernelCancelEventWithSetPattern_opt> pOpt) {
    TRACY_FUNC(_sceKernelCancelEventWithSetPattern, eventId, setPattern, pOpt);
    const SceKernelCancelEventWithSetPattern_opt *opt = pOpt.get(emuenv.mem);
    if (!opt)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceUInt32 *num_wait_threads = opt->pNumWaitThreads.get(emuenv.mem);
    // The count reads 0 if the cancel fails
    if (num_wait_threads)
        *num_wait_threads = 0;
    const EventPtr event = find_event(emuenv, thread_id, eventId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->cancel(setPattern, opt->userData, num_wait_threads);
}

EXPORT(SceInt32, _sceKernelCancelMsgPipe, SceUID msgPipeId, SceUInt32 *pNumSendWaitThreads, SceUInt32 *pNumReceiveWaitThreads) {
    TRACY_FUNC(_sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    return msgpipe->cancel(pNumSendWaitThreads, pNumReceiveWaitThreads);
}

EXPORT(SceInt32, _sceKernelCancelMutex, SceUID mutexId, SceInt32 newCount, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
    // The count reads 0 if the cancel fails
    if (pNumWaitThreads)
        *pNumWaitThreads = 0;
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexId);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return mutex->cancel(thread, newCount, pNumWaitThreads);
}

EXPORT(SceInt32, _sceKernelCancelRWLock, SceUID rwLockId, SceUInt32 *pNumReadWaitThreads, SceUInt32 *pNumWriteWaitThreads, SceInt32 flag) {
    TRACY_FUNC(_sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
    // The counts read 0 if the cancel fails
    if (pNumReadWaitThreads)
        *pNumReadWaitThreads = 0;
    if (pNumWriteWaitThreads)
        *pNumWriteWaitThreads = 0;
    // The flag is checked once the UID names an object, before its class is
    if (!emuenv.kernel.objects.find(rwLockId))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    // Only 0 and 1 are flags, compared as unsigned
    if (static_cast<SceUInt32>(flag) > SCE_KERNEL_RW_LOCK_CANCEL_WITH_WRITE_LOCK)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(rwLockId);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->cancel(emuenv.kernel.get_thread(thread_id), pNumReadWaitThreads, pNumWriteWaitThreads, flag);
}

EXPORT(int, _sceKernelCancelSema, SceUID semaId, SceInt32 setCount, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelSema, semaId, setCount, pNumWaitThreads);
    // The count reads 0 if the cancel fails
    if (pNumWaitThreads)
        *pNumWaitThreads = 0;
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaId);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return semaphore->cancel(setCount, pNumWaitThreads);
}

EXPORT(SceInt32, _sceKernelCancelTimer, SceUID timerId, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelTimer, timerId, pNumWaitThreads);
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timerId);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return timer->cancel(pNumWaitThreads);
}

EXPORT(SceUID, _sceKernelCreateCond, const char *pName, SceUInt32 attr, SceUID mutexId, const SceKernelCondOptParam *pOptParam) {
    TRACY_FUNC(_sceKernelCreateCond, pName, attr, mutexId, pOptParam);
    if (const SceInt32 error = SyncPrimitive::check_name(pName, attr))
        return RET_ERROR(error);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexId);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);

    const auto condvar = std::make_shared<HeavyCond>(attr, pName, mutex, &thread->cpu->mem, thread_id);
    return emuenv.kernel.objects.add(condvar, emuenv.kernel.get_next_uid());
}

EXPORT(SceUID, _sceKernelCreateEventFlag, const char *pName, SceUInt32 attr, SceUInt32 initPattern, const SceKernelEventFlagOptParam *pOptParam) {
    TRACY_FUNC(_sceKernelCreateEventFlag, pName, attr, initPattern, pOptParam);
    const bool is_registry_mgr = pName && std::string_view(pName) == "SceRegMgr";
    if (const SceInt32 error = EventFlag::check_create(pName, attr)) {
        if (is_registry_mgr)
            LOG_WARN("SceRegMgr event flag creation failed: {}", log_hex(error));
        return RET_ERROR(error);
    }

    const auto event = std::make_shared<EventFlag>(attr, pName, initPattern);
    const SceUID result = emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
    if (is_registry_mgr)
        LOG_WARN("SceRegMgr event flag creation returned {}", log_hex(result));
    return result;
}

EXPORT(int, _sceKernelCreateLwCond, Ptr<SceKernelLwCondWork> workarea, const char *name, SceUInt attr, Ptr<SceKernelCreateLwCond_opt> opt) {
    TRACY_FUNC(_sceKernelCreateLwCond, workarea, name, attr, opt);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (!workarea || !is_valid_addr_len(mem, workarea.address(), sizeof(SceKernelLwCondWork))
        || !opt || !is_valid_addr_len(mem, opt.address(), sizeof(SceKernelCreateLwCond_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceKernelCreateLwCond_opt *options = opt.get(mem);
    if (!options->workarea_mutex || !is_valid_addr_len(mem, options->workarea_mutex.address(), sizeof(SceKernelLwMutexWork)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (options->opt_param && !is_valid_addr(mem, options->opt_param.address()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    if (const SceInt32 error = SyncPrimitive::check_name(name, attr))
        return RET_ERROR(error);
    const auto mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, options->workarea_mutex);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);

    const auto condvar = std::make_shared<LwCond>(attr, name, thread, mutex, workarea);
    SceKernelLwCondWork *work = workarea.get(mem);
    *work = {};
    work->uid = emuenv.kernel.objects.add(condvar, emuenv.kernel.get_next_uid());
    work->lwMutexUid = mutex->uid;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelCreateMsgPipeWithLR) {
    TRACY_FUNC(_sceKernelCreateMsgPipeWithLR);
    return UNIMPLEMENTED();
}

// The priority a thread priority argument stands for, the caller's for 0, or ILLEGAL_PRIORITY
static int resolve_priority(int priority, const ThreadState &caller) {
    if (priority == SCE_KERNEL_CURRENT_THREAD_PRIORITY)
        priority = caller.get_priority();
    if (priority >= SCE_KERNEL_HIGHEST_DEFAULT_PRIORITY && priority <= SCE_KERNEL_LOWEST_DEFAULT_PRIORITY)
        priority = SCE_KERNEL_GAME_DEFAULT_PRIORITY_ACTUAL + (priority - SCE_KERNEL_DEFAULT_PRIORITY);
    if (priority < SCE_KERNEL_HIGHEST_PRIORITY_USER || priority > SCE_KERNEL_LOWEST_PRIORITY_USER)
        return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    return priority;
}

EXPORT(int, _sceKernelCreateMutex, const char *name, SceUInt attr, int init_count, Ptr<SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(_sceKernelCreateMutex, name, attr, init_count, opt_param);
    const bool is_registry_mgr = name && std::string_view(name) == "SceRegMgr";
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const bool secondary = !emuenv.kernel.is_primary_address_space(mem);
    SceKernelMutexOptParam options{};
    const SceKernelMutexOptParam *opt = nullptr;
    if (opt_param) {
        if (secondary) {
            if (!threadmgr::copy_sync_guest_bytes(mem, opt_param.address(), &options, sizeof(options), false))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
            opt = &options;
        } else {
            if (!is_valid_addr_len(mem, opt_param.address(), sizeof(options)))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
            opt = opt_param.get(mem);
        }
    }
    if (const SceInt32 error = Mutex::check_create(name, attr, init_count, opt, false)) {
        if (is_registry_mgr)
            LOG_WARN("SceRegMgr mutex creation failed: {}", log_hex(error));
        return RET_ERROR(error);
    }
    int ceiling = SCE_KERNEL_LOWEST_PRIORITY_KERNEL;
    if (attr & SCE_KERNEL_MUTEX_ATTR_CEILING) {
        ceiling = resolve_priority(opt->ceilingPriority, *thread);
        // A creator that takes the mutex at once can't have a priority below its ceiling
        if (ceiling < 0 || (init_count > 0 && ceiling > thread->get_priority()))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    }

    const auto mutex = std::make_shared<HeavyMutex>(attr, name, init_count, thread, ceiling, secondary ? &mem : nullptr);
    const SceUID result = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    if (is_registry_mgr)
        LOG_WARN("SceRegMgr mutex creation returned {}", log_hex(result));
    return result;
}

EXPORT(SceUID, _sceKernelCreateRWLock, const char *name, SceUInt32 attr, SceKernelMutexOptParam *opt_param) {
    TRACY_FUNC(_sceKernelCreateRWLock, name, attr, opt_param);
    if (const SceInt32 error = RWLock::check_create(name, attr))
        return RET_ERROR(error);

    const auto rwlock = std::make_shared<RWLock>(attr, name);
    return emuenv.kernel.objects.add(rwlock, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateSema, const char *name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt) {
    TRACY_FUNC(_sceKernelCreateSema, name, attr, initVal, opt);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    SceKernelCreateSema_opt options{};
    if (!opt || !threadmgr::copy_sync_guest_bytes(mem, opt.address(), &options, sizeof(options), false))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceInt32 max_val = options.maxVal;
    if (const SceInt32 error = Semaphore::check_create(name, attr, initVal, max_val))
        return RET_ERROR(error);

    MemState *const owner = emuenv.kernel.is_primary_address_space(mem) ? nullptr : &mem;
    const auto semaphore = std::make_shared<Semaphore>(attr, name, initVal, max_val, owner, thread_id);
    return emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateSema_16XX, const char *name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt) {
    TRACY_FUNC(_sceKernelCreateSema_16XX, name, attr, initVal, opt);
    return CALL_EXPORT(_sceKernelCreateSema, name, attr, initVal, opt);
}

EXPORT(SceUID, _sceKernelCreateSimpleEvent, const char *name, SceUInt32 attr, SceUInt32 init_pattern, const SceKernelSimpleEventOptParam *pOptParam) {
    TRACY_FUNC(_sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
    if (const SceInt32 error = SimpleEvent::check_create(name, attr, init_pattern))
        return RET_ERROR(error);

    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto event = std::make_shared<SimpleEvent>(attr, name, init_pattern, thread_id, *pid);
    return emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateTimer, const char *name, SceUInt32 attr, const uint32_t *opt_params) {
    TRACY_FUNC(_sceKernelCreateTimer, name, attr, opt_params);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    std::array<char, SCE_UID_NAMELEN + 1> name_copy{};
    const int name_length = copy_guest_string(caller->cpu->mem, Ptr<const char>(name, caller->cpu->mem), name_copy);
    if (name_length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if ((attr & SCE_KERNEL_ATTR_OPENABLE) && name_length > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    if (const SceInt32 error = SyncPrimitive::check_name(name_copy.data(), attr))
        return RET_ERROR(error);

    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto timer = std::make_shared<Timer>(attr, name_copy.data(), thread_id, *pid);
    return emuenv.kernel.objects.add(timer, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelDeleteLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelDeleteLwCond, workarea);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condition = threadmgr::find_lw_cond(emuenv.kernel, *thread, workarea);
    if (!condition)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    SceKernelLwCondWork *work = workarea.get(thread->cpu->mem);
    const SceUID lightweight_condition_id = condition->uid;

    if (!emuenv.kernel.objects.remove<LwCond>(lightweight_condition_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);

    work->uid = SCE_UID_INVALID_UID;
    work->lwMutexUid = SCE_UID_INVALID_UID;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelDeleteLwMutex, Ptr<SceKernelLwMutexWork> workarea) {
    TRACY_FUNC(_sceKernelDeleteLwMutex, workarea);
    if (!workarea)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, workarea);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);
    const auto lightweight_mutex_id = mutex->uid;

    if (!emuenv.kernel.objects.remove<LwMutex>(lightweight_mutex_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelExitCallback, SceInt32 value) {
    TRACY_FUNC(_sceKernelExitCallback, value);
    // Ends the innermost callback or handler run, which returns value
    CPUState &cpu = *emuenv.kernel.get_thread(thread_id)->cpu;
    cpu.set_pc(cpu.return_pc);
    return value;
}

EXPORT(SceInt32, _sceKernelGetCallbackInfo, SceUID callbackId, SceKernelCallbackInfo *pInfo) {
    TRACY_FUNC(_sceKernelGetCallbackInfo, callbackId, pInfo);
    // The size is checked before the UID, and a NULL info after it
    if (pInfo && pInfo->size > sizeof(*pInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    const CallbackPtr cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (!pInfo)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const Callback::Notification pending = owner->callback_notifications(*cb);

    SceKernelCallbackInfo info{};
    info.callbackId = callbackId;
    std::ranges::copy(cb->name, info.name);
    info.attr = 0;
    info.threadId = cb->thread_id;
    info.callbackFunc = cb->cb_func;
    info.notifyId = pending.notifier_id;
    info.notifyCount = static_cast<SceInt32>(pending.count);
    info.notifyArg = pending.arg;
    info.pCommon = cb->userdata;
    write_info(pInfo, info);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetCondInfo, SceUID condId, Ptr<SceKernelCondInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetCondInfo, condId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condId);
    SceKernelCondInfo full;
    if (!condvar || condvar->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);

    SceKernelCondInfo *info = pInfo.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    write_info(info, full);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetEventFlagInfo, SceUID evfId, Ptr<SceKernelEventFlagInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetEventFlagInfo, evfId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto [eventflag, opened] = emuenv.kernel.objects.find_event_flag_reference<EventFlag>(evfId);
    SceKernelEventFlagInfo full;
    if (!eventflag || eventflag->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);

    SceKernelEventFlagInfo *info = pInfo.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    full.evfId = evfId;
    if (opened)
        full.attr |= 0x00080000U;
    write_info(info, full);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetEventInfo, SceUID eventId, Ptr<SceKernelEventInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetEventInfo, eventId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceKernelEventInfo full;
    const EventPtr event = find_event(emuenv, thread_id, eventId);
    if (!event || event->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);

    SceKernelEventInfo *info = pInfo.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    write_info(info, full);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetEventPattern, SceUID event_id, SceUInt32 *get_pattern) {
    TRACY_FUNC(_sceKernelGetEventPattern, event_id, get_pattern);
    const EventPtr event = find_event(emuenv, thread_id, event_id);
    SceUInt32 pattern;
    if (!event || event->get_pattern(pattern) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (!get_pattern)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    *get_pattern = pattern;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetLwCondInfo, Ptr<SceKernelLwCondWork> workarea, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetLwCondInfo, workarea, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const auto condvar = threadmgr::find_lw_cond(emuenv.kernel, *caller, workarea);
    SceKernelLwCondInfo full;
    if (!condvar || condvar->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);

    SceKernelLwCondInfo *info = pInfo.get(mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);

    write_info(info, full);
    // The UID from the work area, whatever size the game asked for
    info->uid = condvar->uid;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetLwCondInfoById, SceUID lwCondId, Ptr<SceKernelLwCondInfo> pInfo, const SceSize *size) {
    TRACY_FUNC(_sceKernelGetLwCondInfoById, lwCondId, pInfo, size);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!size)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceKernelLwCondInfo *info = pInfo.get(caller->cpu->mem);
    if (info && *size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const std::shared_ptr<LwCond> condvar = emuenv.kernel.objects.find<LwCond>(lwCondId);
    SceKernelLwCondInfo full;
    if (!condvar || condvar->address_space != &caller->cpu->mem || condvar->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    write_info(info, full, *size);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetLwMutexInfoById, SceUID lightweight_mutex_id, Ptr<SceKernelLwMutexInfo> info, SceSize size) {
    TRACY_FUNC(_sceKernelGetLwMutexInfoById, lightweight_mutex_id, info, size);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::shared_ptr<LwMutex> mutex = emuenv.kernel.objects.find<LwMutex>(lightweight_mutex_id);
    SceKernelLwMutexInfo full;
    if (!mutex || mutex->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);

    SceKernelLwMutexInfo *info_data = info.get(caller->cpu->mem);
    if (!info_data)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (info_data->size > sizeof(*info_data))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    write_info(info_data, full);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetMsgPipeInfo, SceUID msgPipeId, SceKernelMppInfo *pInfo) {
    TRACY_FUNC(_sceKernelGetMsgPipeInfo, msgPipeId, pInfo);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    SceKernelMppInfo info;
    if (!msgpipe || msgpipe->info(info) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    if (!pInfo)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (pInfo->size > sizeof(*pInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    write_info(pInfo, info);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetMutexInfo, SceUID mutexId, SceKernelMutexInfo *pInfo) {
    TRACY_FUNC(_sceKernelGetMutexInfo, mutexId, pInfo);
    if (!pInfo)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (pInfo->size > sizeof(*pInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const std::shared_ptr<HeavyMutex> mutex = emuenv.kernel.objects.find<HeavyMutex>(mutexId);
    SceKernelMutexInfo info;
    if (!mutex || mutex->info(info) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);

    write_info(pInfo, info);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetRWLockInfo, SceUID rwlockId, SceKernelRWLockInfo *info) {
    TRACY_FUNC(_sceKernelGetRWLockInfo, rwlockId, info);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(rwlockId);
    SceKernelRWLockInfo full;
    if (!rwlock || rwlock->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);

    write_info(info, full);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetSemaInfo, SceUID semaId, Ptr<SceKernelSemaInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetSemaInfo, semaId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaId);
    SceKernelSemaInfo full;
    if (!semaphore || semaphore->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);

    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        SceSize size = 0;
        if (!pInfo || !threadmgr::copy_sync_guest_bytes(caller->cpu->mem, pInfo.address(), &size, sizeof(size), false))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        if (size > sizeof(full))
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        full.size = sizeof(full);
        if (!threadmgr::copy_sync_guest_bytes(caller->cpu->mem, pInfo.address(), &full, size, true))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return SCE_KERNEL_OK;
    }
    SceKernelSemaInfo *info = pInfo.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    write_info(info, full);

    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetSystemInfo) {
    TRACY_FUNC(_sceKernelGetSystemInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelGetSystemTime) {
    TRACY_FUNC(_sceKernelGetSystemTime);
    return UNIMPLEMENTED();
}

// Returns the error for a register info of the given size, or 0
static int register_info_size_error(SceSize size, SceSize expected) {
    if (size < expected)
        return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
    if (size > expected)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    return 0;
}

// Finds the thread a ForVM call may act on. Returns 0 or the error.
static int vm_target(EmuEnvState &emuenv, SceUID thread_id, SceUID target_id, ThreadStatePtr &thread) {
    if (target_id == thread_id)
        return SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
    thread = emuenv.kernel.get_thread(target_id);
    if (!thread)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!(thread->thread_attr & SCE_KERNEL_THREAD_ATTR_VM))
        return SCE_KERNEL_ERROR_ILLEGAL_PERMISSION;
    return 0;
}

EXPORT(int, _sceKernelGetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(_sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceKernelThreadCpuRegisterInfo *infoCpu = pCpuRegisterInfo.get(caller->cpu->mem);
    SceKernelThreadVfpRegisterInfo *infoVfp = pVfpRegisterInfo.get(caller->cpu->mem);
    if (infoCpu) {
        if (const int error = register_info_size_error(infoCpu->size, sizeof(*infoCpu)))
            return RET_ERROR(error);
    }
    if (infoVfp) {
        if (const int error = register_info_size_error(infoVfp->size, sizeof(*infoVfp)))
            return RET_ERROR(error);
    }

    ThreadStatePtr thread;
    if (const int error = vm_target(emuenv, thread_id, threadId, thread))
        return RET_ERROR(error);

    CPUContext context;
    bool in_kernel_call = false;
    if (const SceInt32 error = thread->get_vm_context(context, in_kernel_call))
        return RET_ERROR(error);

    if (infoCpu) {
        // A thread a guest can suspend runs in user mode
        infoCpu->cpsr = (context.cpsr & ~0x1FU) | 0x10;
        static_assert(sizeof(infoCpu->reg) == sizeof(context.cpu_registers));
        memcpy(infoCpu->reg, context.cpu_registers.data(), sizeof(infoCpu->reg));
        infoCpu->sb = 100000; // Todo
        infoCpu->st = 100000; // Todo
        infoCpu->teehbr = 100000; // Todo
        infoCpu->tpidrurw = context.tpidrurw;
    }

    if (infoVfp) {
        static_assert(sizeof(infoVfp->reg) == sizeof(context.fpu_registers));
        if (in_kernel_call) {
            // Inside a syscall a Vita reports the FPSCR the kernel runs with, and only d8 to d15,
            // which a call keeps. Every other d register reads this NaN.
            constexpr uint32_t SCRUBBED[2] = { 0x7F80DEADU, 0x7FF8DEADU };
            infoVfp->fpscr = SCE_KERNEL_THREAD_INITIAL_FPSCR;
            for (size_t i = 0; i < std::size(infoVfp->reg); i += 2)
                memcpy(&infoVfp->reg[i], SCRUBBED, sizeof(SCRUBBED));
            // d8 to d15 are s16 to s31
            memcpy(&infoVfp->reg[16], &context.fpu_registers[16], 16 * sizeof(infoVfp->reg[0]));
        } else {
            // A thread stopped in its own code has its own VFP state
            infoVfp->fpscr = context.fpscr;
            memcpy(infoVfp->reg, context.fpu_registers.data(), sizeof(infoVfp->reg));
        }
    }

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetThreadCpuAffinityMask, SceUID thid) {
    TRACY_FUNC(_sceKernelGetThreadCpuAffinityMask, thid);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid ? thid : thread_id);

    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || (!emuenv.kernel.is_primary_address_space(caller->cpu->mem) && &caller->cpu->mem != &thread->cpu->mem))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto info = thread->info();
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    return info->currentCpuAffinityMask;
}

EXPORT(int, _sceKernelGetThreadEventInfo) {
    TRACY_FUNC(_sceKernelGetThreadEventInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelGetThreadExitStatus, SceUID thid, SceInt32 *pExitStatus) {
    TRACY_FUNC(_sceKernelGetThreadExitStatus, thid, pExitStatus);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid ? thid : thread_id);
    if (!thread)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!pExitStatus)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    const auto info = thread->info();
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (info->status != SCE_KERNEL_THREAD_STATUS_DORMANT)
        return SCE_KERNEL_ERROR_NOT_DORMANT;
    // A thread that never started has no exit status yet
    if (info->exitStatus == static_cast<SceInt32>(SCE_KERNEL_ERROR_DORMANT))
        return SCE_KERNEL_ERROR_DORMANT;
    *pExitStatus = info->exitStatus;
    return 0;
}

EXPORT(SceInt32, _sceKernelGetThreadInfo, SceUID threadId, Ptr<SceKernelThreadInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetThreadInfo, threadId, pInfo);
    STUBBED("STUB");
    if (const SceInt32 error = threadmgr::get_thread_info(emuenv.kernel, thread_id, threadId, pInfo))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetThreadRunStatus) {
    TRACY_FUNC(_sceKernelGetThreadRunStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelGetTimerBase) {
    TRACY_FUNC(_sceKernelGetTimerBase);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceKernelGetTimerEventRemainingTime, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(_sceKernelGetTimerEventRemainingTime, timer_handle, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // The time reads 0 when the call fails
    uint64_t left = 0;
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    const SceInt32 result = timer ? timer->remaining_time(left) : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;
    *time = left;
    if (result < 0)
        return RET_ERROR(result);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetTimerInfo, SceUID timer_handle, Ptr<SceKernelTimerInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetTimerInfo, timer_handle, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceKernelTimerInfo full;
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer || timer->timer_info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);

    SceKernelTimerInfo *info = pInfo.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (info->size > sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    // A running timer's base is the process time it counts from
    if (full.active)
        full.baseTime = emuenv.kernel.process_time_at(full.baseTime);
    write_info(info, full);

    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetTimerTime) {
    TRACY_FUNC(_sceKernelGetTimerTime);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count, unsigned int *ptimeout) {
    TRACY_FUNC(_sceKernelLockLwMutex, workarea, lock_count, ptimeout);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const MutexPtr mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, workarea);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);
    SceUInt32 time_left = ptimeout ? *ptimeout : 0;
    const SceInt32 result = mutex->acquire(mem, thread, lock_count, ptimeout ? &time_left : nullptr, false);
    if (ptimeout)
        *ptimeout = time_left;
    return result;
}

EXPORT(int, _sceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockMutex, mutexid, lock_count, timeout);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexid);
    if (!mutex) {
        LOG_ERROR_ONCE("Thread {} could not find accessible mutex {}", thread_id, log_hex(mutexid));
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    }
    SceUInt32 time_left = 0;
    if (timeout) {
        MemState &mem = thread->cpu->mem;
        if (!read_guest_memory(mem, timeout.address(), &time_left, sizeof(time_left))
            || !prepare_guest_memory_write(mem, timeout.address(), sizeof(time_left)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    const SceInt32 result = mutex->acquire(thread->cpu->mem, thread, lock_count, timeout ? &time_left : nullptr, false);
    if (timeout && !write_guest_memory(thread->cpu->mem, timeout.address(), &time_left, sizeof(time_left)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockMutexCB, SceUID mutexId, SceInt32 lockCount, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexId);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = mutex->acquire(thread->cpu->mem, thread, lockCount, pTimeout ? &time_left : nullptr, true);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelLockReadRWLock, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelLockReadRWLock, lock_id, timeout);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    SceUInt32 time_left = timeout ? *timeout : 0;
    const SceInt32 result = rwlock->acquire_read(emuenv.kernel.get_thread(thread_id), timeout ? &time_left : nullptr, false);
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelLockReadRWLockCB, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelLockReadRWLockCB, lock_id, timeout);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    SceUInt32 time_left = timeout ? *timeout : 0;
    const SceInt32 result = rwlock->acquire_read(emuenv.kernel.get_thread(thread_id), timeout ? &time_left : nullptr, true);
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelLockWriteRWLock, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelLockWriteRWLock, lock_id, timeout);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    SceUInt32 time_left = timeout ? *timeout : 0;
    const SceInt32 result = rwlock->acquire_write(emuenv.kernel.get_thread(thread_id), timeout ? &time_left : nullptr, false);
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelLockWriteRWLockCB, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelLockWriteRWLockCB, lock_id, timeout);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    SceUInt32 time_left = timeout ? *timeout : 0;
    const SceInt32 result = rwlock->acquire_write(emuenv.kernel.get_thread(thread_id), timeout ? &time_left : nullptr, true);
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(int, _sceKernelPMonThreadGetCounter) {
    TRACY_FUNC(_sceKernelPMonThreadGetCounter);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelPollEvent, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data) {
    TRACY_FUNC(_sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
    // The values a poll doesn't write read 0
    if (result_pattern)
        *result_pattern = 0;
    if (user_data)
        *user_data = 0;
    if (const EventPtr event = find_event(emuenv, thread_id, event_id))
        return event->poll(bit_pattern, result_pattern, user_data);
    return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
}

EXPORT(int, _sceKernelPollEventFlag, SceUID event_id, unsigned int flags, unsigned int wait, unsigned int *outBits) {
    TRACY_FUNC(_sceKernelPollEventFlag, event_id, flags, wait, outBits);
    // The bits read 0 unless the poll gets to check them
    if (outBits)
        *outBits = 0;
    const EventFlagPtr event = emuenv.kernel.objects.find<EventFlag>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->poll(thread_id, flags, wait, outBits);
}

EXPORT(int, _sceKernelPulseEventWithNotifyCallback) {
    TRACY_FUNC(_sceKernelPulseEventWithNotifyCallback);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelReceiveMsgPipeVector) {
    TRACY_FUNC(_sceKernelReceiveMsgPipeVector);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelReceiveMsgPipeVectorCB) {
    TRACY_FUNC(_sceKernelReceiveMsgPipeVectorCB);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelRegisterThreadEventHandler, const char *name, SceUID thread_mask, SceUInt32 mask, sceKernelRegisterThreadEventHandlerOpt *opt) {
    TRACY_FUNC(_sceKernelRegisterThreadEventHandler, name, thread_mask, mask, opt);
    if (!opt)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    SceUID target = thread_mask;
    SceUID target_process_id = 0;
    if (thread_mask == 0) {
        target = thread_id;
    } else if (thread_mask == SCE_KERNEL_THREAD_EVENT_TARGET_PROCESS) {
        const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
        if (!caller)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
        if (!identity) {
            LOG_ERROR("Cannot register process thread event handler without a process identity");
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        }
        target_process_id = identity->pid;
    }
    const ThreadEventRegistration registration{ opt->handler, opt->common, target, target_process_id };
    const std::lock_guard<std::mutex> event_lock(emuenv.kernel.thread_event_mutex);

    if (mask & SCE_KERNEL_THREAD_EVENT_TYPE_START) {
        if (emuenv.kernel.thread_event_start.handler)
            LOG_WARN("Multiple thread handlers are not supported");

        emuenv.kernel.thread_event_start = registration;
    }

    if (mask & SCE_KERNEL_THREAD_EVENT_TYPE_END) {
        if (emuenv.kernel.thread_event_end.handler)
            LOG_WARN("Multiple thread handlers are not supported");

        emuenv.kernel.thread_event_end = registration;
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelSendMsgPipeVector) {
    TRACY_FUNC(_sceKernelSendMsgPipeVector);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelSendMsgPipeVectorCB) {
    TRACY_FUNC(_sceKernelSendMsgPipeVectorCB);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelSetEventWithNotifyCallback) {
    TRACY_FUNC(_sceKernelSetEventWithNotifyCallback);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelSetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(_sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(threadId);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    SceKernelThreadCpuRegisterInfo *infoCpu = pCpuRegisterInfo.get(caller->cpu->mem);
    if (infoCpu) {
        if (infoCpu->size != sizeof(*infoCpu))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT_SIZE);

        // Todo
    }

    SceKernelThreadVfpRegisterInfo *infoVfp = pVfpRegisterInfo.get(caller->cpu->mem);
    if (infoVfp) {
        if (infoVfp->size != sizeof(*infoVfp))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT_SIZE);

        // Todo
    }

    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceKernelSetTimerEvent, SceUID timer_handle, SceInt32 type, Ptr<SceKernelSysClock> interval, SceInt32 repeats) {
    TRACY_FUNC(_sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const TimerPtr timer = find_process_timer(emuenv, thread_id, timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    if (!interval)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceKernelSysClock interval_value;
    if (!read_guest_memory(caller->cpu->mem, interval.address(), &interval_value, sizeof(interval_value)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return timer->set_event(type, interval_value, repeats);
}

EXPORT(SceInt32, _sceKernelSetTimerTime, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(_sceKernelSetTimerTime, timer_handle, time);
    // The new time is read before the timer is looked up, and the old one goes back in its place
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    const auto old_time = timer->set_time(*time);
    if (!old_time)
        return RET_ERROR(old_time.error());
    *time = *old_time;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelSignalLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelSignalLwCond, workarea);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const CondvarPtr condvar = threadmgr::find_lw_cond(emuenv.kernel, *thread, workarea);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::Any));
}

EXPORT(int, _sceKernelSignalLwCondAll, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelSignalLwCondAll, workarea);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const CondvarPtr condvar = threadmgr::find_lw_cond(emuenv.kernel, *thread, workarea);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::All));
}

EXPORT(int, _sceKernelSignalLwCondTo) {
    TRACY_FUNC(_sceKernelSignalLwCondTo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelStartThread, SceUID thid, SceSize arglen, Ptr<void> argp) {
    TRACY_FUNC(_sceKernelStartThread, thid, arglen, argp);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto thread = emuenv.kernel.get_thread(thid);

    if (!thread) {
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }

    if (&caller->cpu->mem != &thread->cpu->mem) {
        LOG_WARN("Thread {} cannot start thread {} from a different address space", thread_id, thid);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    if (arglen > 0 && (!argp || !is_valid_addr_len(caller->cpu->mem, argp.address(), arglen)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const int res = thread->start(arglen, argp, true);
    if (res < 0) {
        return RET_ERROR(res);
    }
    return res;
}

EXPORT(int, _sceKernelTryReceiveMsgPipeVector) {
    TRACY_FUNC(_sceKernelTryReceiveMsgPipeVector);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelTrySendMsgPipeVector) {
    TRACY_FUNC(_sceKernelTrySendMsgPipeVector);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelUnlockLwMutex) {
    TRACY_FUNC(_sceKernelUnlockLwMutex);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceKernelWaitCond, SceUID condId, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitCond, condId, pTimeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condId);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = condvar->wait(caller->cpu->mem, caller, pTimeout ? &time_left : nullptr, false);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelWaitCondCB, SceUID condId, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitCondCB, condId, pTimeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condId);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = condvar->wait(caller->cpu->mem, caller, pTimeout ? &time_left : nullptr, true);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelWaitEvent, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelWaitEvent, event_id, bit_pattern, result_pattern, user_data, timeout);
    return wait_event(emuenv, export_name, thread_id, event_id, bit_pattern, result_pattern, user_data, timeout, false);
}

EXPORT(SceInt32, _sceKernelWaitEventCB, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, user_data, timeout);
    return wait_event(emuenv, export_name, thread_id, event_id, bit_pattern, result_pattern, user_data, timeout, true);
}

EXPORT(SceInt32, _sceKernelWaitEventFlag, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, SceUInt32 *pResultPat, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitEventFlag, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    return wait_event_flag(emuenv, export_name, thread_id, evfId, bitPattern, waitMode, pResultPat, pTimeout, false);
}

EXPORT(SceInt32, _sceKernelWaitEventFlagCB, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, SceUInt32 *pResultPat, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    return wait_event_flag(emuenv, export_name, thread_id, evfId, bitPattern, waitMode, pResultPat, pTimeout, true);
}

EXPORT(int, _sceKernelWaitException) {
    TRACY_FUNC(_sceKernelWaitException);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelWaitExceptionCB) {
    TRACY_FUNC(_sceKernelWaitExceptionCB);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelWaitLwCond, Ptr<SceKernelLwCondWork> workarea, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelWaitLwCond, workarea, timeout);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const CondvarPtr condvar = threadmgr::find_lw_cond(emuenv.kernel, *thread, workarea);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    SceUInt32 time_left = timeout ? *timeout : 0;
    const SceInt32 result = condvar->wait(mem, thread, timeout ? &time_left : nullptr, false);
    if (timeout)
        *timeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelWaitLwCondCB, Ptr<SceKernelLwCondWork> pWork, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitLwCondCB, pWork, pTimeout);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const CondvarPtr condvar = threadmgr::find_lw_cond(emuenv.kernel, *thread, pWork);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = condvar->wait(mem, thread, pTimeout ? &time_left : nullptr, true);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelWaitMultipleEvents, SceKernelWaitEvent *events, SceUInt32 count, SceUInt32 mode, SceKernelWaitMultipleEventsOpt *opt) {
    TRACY_FUNC(_sceKernelWaitMultipleEvents, events, count, mode, opt);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceKernelWaitMultipleEventsCB, SceKernelWaitEvent *events, SceUInt32 count, SceUInt32 mode, SceKernelWaitMultipleEventsOpt *opt) {
    TRACY_FUNC(_sceKernelWaitMultipleEventsCB, events, count, mode, opt);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceKernelWaitSema, SceUID semaId, SceInt32 needCount, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitSema, semaId, needCount, pTimeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaId);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = semaphore->wait(caller, needCount, pTimeout ? &time_left : nullptr, false);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(SceInt32, _sceKernelWaitSemaCB, SceUID semaId, SceInt32 needCount, SceUInt32 *pTimeout) {
    TRACY_FUNC(_sceKernelWaitSemaCB, semaId, needCount, pTimeout);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaId);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    SceUInt32 time_left = pTimeout ? *pTimeout : 0;
    const SceInt32 result = semaphore->wait(caller, needCount, pTimeout ? &time_left : nullptr, true);
    if (pTimeout)
        *pTimeout = time_left;
    return result;
}

EXPORT(int, _sceKernelWaitSignal, uint32_t unknown, uint32_t delay, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelWaitSignal, unknown, delay, timeout);
    return emuenv.kernel.get_thread(thread_id)->wait_for_signal(timeout, false);
}

EXPORT(int, _sceKernelWaitSignalCB, uint32_t unknown, uint32_t delay, SceUInt32 *timeout) {
    TRACY_FUNC(_sceKernelWaitSignalCB, unknown, delay, timeout);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    thread->process_callbacks();
    return thread->wait_for_signal(timeout, true);
}

EXPORT(int, _sceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitThreadEnd, thid, stat, timeout);
    return threadmgr::wait_process_thread_end(emuenv.kernel, thread_id, thid, stat, timeout, false);
}

EXPORT(int, _sceKernelWaitThreadEndCB, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitThreadEndCB, thid, stat, timeout);
    return threadmgr::wait_process_thread_end(emuenv.kernel, thread_id, thid, stat, timeout, true);
}

EXPORT(SceInt32, sceKernelCancelCallback, SceUID callbackId) {
    TRACY_FUNC(sceKernelCancelCallback, callbackId);
    const CallbackPtr cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    owner->cancel_callback(*cb);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelChangeActiveCpuMask) {
    TRACY_FUNC(sceKernelChangeActiveCpuMask);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelChangeThreadCpuAffinityMask, SceUID thid, SceInt32 affinity_mask) {
    TRACY_FUNC(sceKernelChangeThreadCpuAffinityMask, thid, affinity_mask);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid ? thid : thread_id);

    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    constexpr SceInt32 allowed_cpu_mask = SCE_KERNEL_CPU_MASK_USER_ALL | SCE_KERNEL_CPU_MASK_SYSTEM;
    if (affinity_mask & ~allowed_cpu_mask)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CPU_AFFINITY_MASK);

    return thread->change_affinity_mask(affinity_mask);
}

EXPORT(SceInt32, sceKernelChangeThreadPriority2, SceUID thid, SceInt32 priority) {
    TRACY_FUNC(sceKernelChangeThreadPriority2, thid, priority);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid ? thid : thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const int resolved = resolve_priority(priority, *emuenv.kernel.get_thread(thread_id));
    if (resolved < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    return thread->change_priority(resolved);
}

EXPORT(SceInt32, sceKernelChangeThreadPriority, SceUID thid, SceInt32 priority) {
    TRACY_FUNC(sceKernelChangeThreadPriority, thid, priority);
    auto err = CALL_EXPORT(sceKernelChangeThreadPriority2, thid, priority);
    if (err < 0)
        return err;

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelChangeThreadVfpException, SceInt32 clearMask, SceInt32 setMask) {
    TRACY_FUNC(sceKernelChangeThreadVfpException, clearMask, setMask);
    if (((clearMask | setMask) & 0xf7ffff60) != 0 || (clearMask & setMask) != 0) {
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    int &vfp_exception = thread->tls_slot(TLS_VFP_EXCEPTION);
    int old_exception = vfp_exception;
    vfp_exception = setMask | (vfp_exception & ~clearMask);
    STUBBED("");
    return old_exception;
}

EXPORT(SceInt32, sceKernelCheckCallback) {
    TRACY_FUNC(sceKernelCheckCallback);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return caller->process_callbacks();
}

EXPORT(int, sceKernelCheckWaitableStatus) {
    TRACY_FUNC(sceKernelCheckWaitableStatus);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelClearEvent, SceUID event_id, SceUInt32 clear_pattern) {
    TRACY_FUNC(sceKernelClearEvent, event_id, clear_pattern);
    if (const EventPtr event = find_event(emuenv, thread_id, event_id))
        return event->clear(clear_pattern);
    return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
}

EXPORT(SceInt32, sceKernelClearEventFlag, SceUID evfId, SceUInt32 bitPattern) {
    TRACY_FUNC(sceKernelClearEventFlag, evfId, bitPattern);
    const EventFlagPtr event = emuenv.kernel.objects.find<EventFlag>(evfId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->clear(bitPattern);
}

EXPORT(int, sceKernelCloseCond, SceUID condition_variable_id) {
    TRACY_FUNC(sceKernelCloseCond, condition_variable_id);
    // A close of a condition variable is its delete
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condition_variable_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!emuenv.kernel.objects.remove<HeavyCond>(condition_variable_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseEventFlag, SceUID evfId) {
    TRACY_FUNC(sceKernelCloseEventFlag, evfId);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.objects.remove_event_flag_reference(evfId, thread_id, true, uses_legacy_event_flag_uid_rules(emuenv, caller->cpu->mem)))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelCloseMsgPipe, SceUID msgPipeId) {
    TRACY_FUNC(sceKernelCloseMsgPipe, msgPipeId);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.close_msg_pipe_reference<MsgPipe>(msgPipeId);
    if (!msgpipe) {
        LOG_WARN("{}: cannot close message-pipe UID {} because it is not an open reference", export_name, msgPipeId);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    }

    LOG_INFO("{}: closed message-pipe handle UID {} for '{}' (server UID {}, creator process {})", export_name, msgPipeId, msgpipe->name, msgpipe->uid, msgpipe->creator_pid);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseMutex, SceUID mutex_id) {
    TRACY_FUNC(sceKernelCloseMutex, mutex_id);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!threadmgr::find_heavy_mutex(emuenv.kernel, *caller, mutex_id)) {
        LOG_ERROR("sceKernelCloseMutex: thread {} cannot find mutex {}", thread_id, log_hex(mutex_id));
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    }

    // Open mutexes currently use the owner UID, so closing validates without deleting the object.
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseMutex_089) {
    TRACY_FUNC(sceKernelCloseMutex_089);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCloseRWLock) {
    TRACY_FUNC(sceKernelCloseRWLock);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelCloseSema, SceUID sema_id) {
    TRACY_FUNC(sceKernelCloseSema, sema_id);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, sema_id);
    if (!semaphore) {
        LOG_ERROR("sceKernelCloseSema: thread {} cannot find semaphore {}", thread_id, log_hex(sema_id));
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    }

    if (const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem)) {
        emuenv.kernel.objects.close_semaphore_reference(sema_id, identity->pid, thread_id);
    }

    // Open semaphores share the server UID, closing validates the object and releases its tracked reference.
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelCloseSimpleEvent, SceUID event_id) {
    TRACY_FUNC(sceKernelCloseSimpleEvent, event_id);
    const SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SIMPLE_EVENT_ID);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    // The event stays, only the close event tells its waiters. A delete that came first wins.
    if (event->set_system_event(SCE_KERNEL_EVENT_CLOSE, system_event_user_data(thread_id, *pid)) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SIMPLE_EVENT_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseTimer) {
    TRACY_FUNC(sceKernelCloseTimer);
    return STUBBED("References not implemented.");
}

// Copies a guest string of at most out.size() - 1 characters to out. Returns its length, out.size() if it is longer, or -1 if a byte isn't mapped.
static int copy_guest_string(const MemState &mem, Ptr<const char> str, std::span<char> out) {
    const int size = static_cast<int>(out.size());
    for (int length = 0; length < size; length++) {
        const Address addr = str.address() + length;
        if (!is_valid_addr(mem, addr)) {
            out[0] = '\0';
            return -1;
        }
        const char c = *Ptr<const char>(addr).get(mem);
        out[length] = c;
        if (c == '\0')
            return length;
    }
    out[size - 1] = '\0';
    return size;
}

EXPORT(SceUID, sceKernelCreateCallback, Ptr<const char> name, SceUInt32 attr, Ptr<SceKernelCallbackFunction> callbackFunc, Ptr<void> pCommon) {
    TRACY_FUNC(sceKernelCreateCallback, name, attr, callbackFunc, pCommon);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // The name is read up to one byte past the kept length
    char name_copy[SCE_UID_NAMELEN + 1];
    const int name_length = copy_guest_string(mem, name, name_copy);
    if (name_length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // With the openable attribute, a name past the kept length is refused before the attribute
    if ((attr & SCE_KERNEL_ATTR_OPENABLE) && name_length > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    if (attr)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    if (!is_valid_addr(mem, callbackFunc.address() & ~1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return emuenv.kernel.objects.add(std::make_shared<Callback>(thread_id, name_copy, callbackFunc, pCommon), emuenv.kernel.get_next_uid());
}

// Whether a game may create a thread with this priority, absolute or relative to the default one
static bool is_user_priority(int priority) {
    return (priority >= SCE_KERNEL_HIGHEST_PRIORITY_USER && priority <= SCE_KERNEL_LOWEST_PRIORITY_USER)
        || (priority >= SCE_KERNEL_HIGHEST_DEFAULT_PRIORITY && priority <= SCE_KERNEL_LOWEST_DEFAULT_PRIORITY);
}

// The attributes sceKernelCreateThread takes
constexpr SceUInt32 THREAD_CREATE_ATTRS = SCE_KERNEL_THREAD_ATTR_UNKNOWN_2000 | SCE_KERNEL_THREAD_ATTR_NOUSE_VFP | SCE_KERNEL_THREAD_ATTR_VM | SCE_KERNEL_THREAD_ATTR_USER;
constexpr SceUInt32 THREAD_ATTR_UNKNOWN_02000000 = 0x02000000U;

EXPORT(int, sceKernelCreateThreadForUser, const char *name, SceKernelThreadEntry entry, int init_priority, SceKernelCreateThread_opt *options) {
    TRACY_FUNC(sceKernelCreateThreadForUser, name, entry, init_priority, options);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity) {
        LOG_ERROR("Cannot create thread: caller {} has no process identity", thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const bool is_shell = identity->is_shell();
    const bool shell_priority = is_shell && init_priority > SCE_KERNEL_LOWEST_PRIORITY_USER && init_priority <= 255;
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceUInt32 allowed_attrs = THREAD_CREATE_ATTRS | THREAD_ATTR_UNKNOWN_02000000;
    const SceUInt32 allowed_cpu_mask = SCE_KERNEL_CPU_MASK_USER_ALL | SCE_KERNEL_CPU_MASK_SYSTEM;
    if (!entry)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!options)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    LOG_DEBUG("Creating thread '{}' with priority {} and options: stack_size {}, cpu_affinity_mask {}, attr {}", name, init_priority, options->stack_size, log_hex(options->cpu_affinity_mask), log_hex(options->attr));
    const SceUInt32 cpu_affinity_mask = options->cpu_affinity_mask;
    if (init_priority != SCE_KERNEL_CURRENT_THREAD_PRIORITY && !is_user_priority(init_priority) && !shell_priority) {
        LOG_WARN("Thread '{}' rejected: invalid priority {}", name, init_priority);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    }
    if (options->stack_size <= 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);
    if (cpu_affinity_mask & ~allowed_cpu_mask) {
        LOG_WARN("Thread '{}' rejected: invalid CPU affinity {}", name, log_hex(cpu_affinity_mask));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CPU_AFFINITY_MASK);
    }
    if (options->attr & ~allowed_attrs) {
        LOG_WARN("Thread '{}' rejected: invalid attributes {}", name, log_hex(options->attr));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    }
    // The new thread starts at the creating thread's current priority
    if (init_priority == SCE_KERNEL_CURRENT_THREAD_PRIORITY)
        init_priority = caller->get_priority();

    const ThreadStatePtr thread = emuenv.kernel.create_thread_from_caller(caller, name, entry.cast<void>(), init_priority, cpu_affinity_mask, options->stack_size, options->attr);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (shell_priority)
        LOG_WARN("Shell thread '{}' created with experimental priority {}", name, init_priority);
    if (options->attr & THREAD_ATTR_UNKNOWN_02000000)
        LOG_WARN("Thread '{}' created with attribute 0x02000000; its effect is not emulated", name);
    if (is_shell && (options->cpu_affinity_mask & SCE_KERNEL_CPU_MASK_SYSTEM))
        LOG_INFO("Shell thread '{}' created with system CPU affinity {}", name, log_hex(options->cpu_affinity_mask));
    return thread->id;
}

EXPORT(int, sceKernelDelayThread, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThread, delay);
    return threadmgr::delay_thread(emuenv.kernel, thread_id, delay, false, false);
}

EXPORT(int, sceKernelDelayThread200, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThread200, delay);
    return threadmgr::delay_thread(emuenv.kernel, thread_id, delay, false, true);
}

EXPORT(int, sceKernelDelayThreadCB, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThreadCB, delay);
    return threadmgr::delay_thread(emuenv.kernel, thread_id, delay, true, false);
}

EXPORT(int, sceKernelDelayThreadCB200, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThreadCB200, delay);
    return threadmgr::delay_thread(emuenv.kernel, thread_id, delay, true, true);
}

EXPORT(int, sceKernelDeleteCallback, SceUID callbackId) {
    TRACY_FUNC(sceKernelDeleteCallback, callbackId);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const CallbackPtr cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (&caller->cpu->mem != &owner->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    if (!owner->delete_callback(*cb, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    return 0;
}

EXPORT(int, sceKernelDeleteCond, SceUID condition_variable_id) {
    TRACY_FUNC(sceKernelDeleteCond, condition_variable_id);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condition_variable_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!emuenv.kernel.objects.remove<HeavyCond>(condition_variable_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteEventFlag, SceUID event_id) {
    TRACY_FUNC(sceKernelDeleteEventFlag, event_id);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.objects.remove_event_flag_reference(event_id, thread_id, false, uses_legacy_event_flag_uid_rules(emuenv, caller->cpu->mem)))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelDeleteMsgPipe, SceUID msgPipeId) {
    TRACY_FUNC(sceKernelDeleteMsgPipe, msgPipeId);

    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe || msgpipe->creator_pid != *process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);

    if (!emuenv.kernel.objects.remove<MsgPipe>(msgPipeId, thread_id, *process_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteMutex, SceUID mutexid) {
    TRACY_FUNC(sceKernelDeleteMutex, mutexid);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    if (!emuenv.kernel.objects.remove<HeavyMutex>(mutexid, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelDeleteRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelDeleteRWLock, lock_id);
    if (!emuenv.kernel.objects.remove<RWLock>(lock_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteSema, SceUID semaid) {
    TRACY_FUNC(sceKernelDeleteSema, semaid);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!threadmgr::find_semaphore(emuenv.kernel, *caller, semaid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    if (!emuenv.kernel.objects.remove<Semaphore>(semaid, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteSimpleEvent, SceUID event_id) {
    TRACY_FUNC(sceKernelDeleteSimpleEvent, event_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (!emuenv.kernel.objects.remove<SimpleEvent>(event_id, thread_id, *pid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SIMPLE_EVENT_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteThread, SceUID thid) {
    TRACY_FUNC(sceKernelDeleteThread, thid);
    // A thread can't delete itself, it has to exit and delete
    if (thid == thread_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.get_thread_process_id(thid) != caller_process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    if (const SceInt32 error = thread->remove_dormant())
        return RET_ERROR(error);
    return 0;
}

EXPORT(int, sceKernelDeleteTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelDeleteTimer, timer_handle);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (!emuenv.kernel.objects.remove<Timer>(timer_handle, thread_id, *pid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelExitDeleteThread, int status) {
    TRACY_FUNC(sceKernelExitDeleteThread, status);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    thread->exit_delete(status);

    return status;
}

EXPORT(SceInt32, sceKernelGetCallbackCount, SceUID callbackId) {
    TRACY_FUNC(sceKernelGetCallbackCount, callbackId);
    const CallbackPtr cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return owner->callback_notifications(*cb).count;
}

// Finds an openable object by name, optionally returning a separate message-pipe reference UID.
template <KernelObjectClass T>
static SceUID open_by_name(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, Ptr<const char> name, bool create_reference = false) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    char name_copy[SCE_UID_NAMELEN + 1];
    const int name_length = copy_guest_string(caller->cpu->mem, name, name_copy);
    if (name_length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (name_length > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);

    const auto found = emuenv.kernel.objects.find_if<T>([&](const T &object) {
        return (object.attr & SCE_KERNEL_ATTR_OPENABLE) && strncmp(object.name, name_copy, sizeof(object.name)) == 0;
    });
    if (!found) {
        LOG_WARN("{}: no openable kernel object named '{}' was found", export_name, name_copy);
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    }
    if (create_reference) {
        if constexpr (T::uid_class == UidClass::msg_pipe) {
            const SceUID handle_id = emuenv.kernel.get_next_uid();
            if (!emuenv.kernel.objects.open_msg_pipe_reference<T>(handle_id, found->uid)) {
                LOG_WARN("{}: named message pipe '{}' disappeared before its reference could be opened", export_name, name_copy);
                return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
            }
            const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
            if (!process_id || found->set_event(MsgPipe::EVENT_OPENED, system_event_user_data(thread_id, *process_id)) != SCE_KERNEL_OK) {
                if (!emuenv.kernel.objects.close_msg_pipe_reference<T>(handle_id))
                    LOG_WARN("{}: failed to close temporary message-pipe reference {}", export_name, handle_id);
                LOG_WARN("{}: named message pipe '{}' disappeared before its open event could be set", export_name, name_copy);
                return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
            }
            return handle_id;
        }
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if constexpr (T::uid_class == UidClass::semaphore) {
        if (found->address_space != &caller->cpu->mem) {
            const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
            if (!identity || !emuenv.kernel.objects.open_semaphore_reference(found->uid, identity->pid)) {
                LOG_WARN("{}: named semaphore '{}' disappeared before its reference could be opened", export_name, name_copy);
                return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
            }
        }
    }
    return found->uid;
}

EXPORT(SceUID, sceKernelGetMsgPipeCreatorId, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelGetMsgPipeCreatorId, pName);
    const SceUID msgpipe_id = open_by_name<MsgPipe>(emuenv, export_name, thread_id, pName);
    if (msgpipe_id < 0)
        return msgpipe_id;

    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgpipe_id);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    return msgpipe->creator_pid;
}

EXPORT(int, sceKernelGetProcessId) {
    TRACY_FUNC(sceKernelGetProcessId);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    return *pid;
}

EXPORT(uint64_t, sceKernelGetSystemTimeWide) {
    TRACY_FUNC(sceKernelGetSystemTimeWide);
    return get_current_time();
}

EXPORT(SceInt32, sceKernelGetThreadCpuAffinityMask, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadCpuAffinityMask, thid);
    return CALL_EXPORT(_sceKernelGetThreadCpuAffinityMask, thid);
}

EXPORT(int, sceKernelGetThreadStackFreeSize, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadStackFreeSize, thid);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thid ? thid : thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return thread->stack_free_size();
}

EXPORT(Ptr<void>, sceKernelGetThreadTLSAddr, SceUID thid, int key) {
    TRACY_FUNC(sceKernelGetThreadTLSAddr, thid, key);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot get TLS address for unknown caller {}", thread_id);
        return {};
    }
    return emuenv.kernel.get_thread_tls_addr(caller->cpu->mem, thid ? thid : thread_id, key);
}

EXPORT(SceInt32, sceKernelGetThreadmgrUIDClass, SceUID uid) {
    TRACY_FUNC(sceKernelGetThreadmgrUIDClass, uid);
    if (emuenv.kernel.get_thread(uid))
        return std::to_underlying(UidClass::thread);
    if (const std::shared_ptr<KernelObject> obj = emuenv.kernel.objects.find(uid))
        return std::to_underlying(obj->get_uid_class());
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> lock(state->mutex);
    // A memory block has no thread manager class
    if (state->blocks.contains(uid))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
}

EXPORT(uint64_t, sceKernelGetTimerBaseWide, SceUID timer_handle) {
    TRACY_FUNC(sceKernelGetTimerBaseWide, timer_handle);
    const TimerPtr timer = find_process_timer(emuenv, thread_id, timer_handle);
    uint64_t base;
    // An error code could be taken for a time, so an unknown timer gets all ones
    if (!timer || timer->get_base(base) != SCE_KERNEL_OK) {
        RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
        return std::numeric_limits<uint64_t>::max();
    }

    return base ? emuenv.kernel.process_time_at(base) : 0;
}

EXPORT(uint64_t, sceKernelGetTimerTimeWide, SceUID timer_handle) {
    TRACY_FUNC(sceKernelGetTimerTimeWide, timer_handle);
    const TimerPtr timer = find_process_timer(emuenv, thread_id, timer_handle);
    uint64_t count;
    // An error code could be taken for a time, so an unknown timer gets all ones
    if (!timer || timer->get_time(count) != SCE_KERNEL_OK) {
        RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
        return std::numeric_limits<uint64_t>::max();
    }

    return count;
}

EXPORT(SceInt32, sceKernelNotifyCallback, SceUID callbackId, SceInt32 notifyArg) {
    TRACY_FUNC(sceKernelNotifyCallback, callbackId, notifyArg);
    const CallbackPtr cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    owner->notify_callback(*cb, notifyArg);

    return SCE_KERNEL_OK;
}

EXPORT(SceUID, sceKernelOpenCond, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenCond, pName);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!pName)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    char name[SCE_UID_NAMELEN + 1];
    const int length = copy_guest_string(caller->cpu->mem, pName, name);
    if (length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (length > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);
    const auto found = emuenv.kernel.objects.find_if<HeavyCond>([&](const HeavyCond &object) {
        const bool accessible = object.address_space ? object.address_space == &caller->cpu->mem : emuenv.kernel.is_primary_address_space(caller->cpu->mem);
        return accessible && (object.attr & SCE_KERNEL_ATTR_OPENABLE) && strncmp(object.name, name, sizeof(object.name)) == 0;
    });
    return found ? found->uid : RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
}

EXPORT(SceUID, sceKernelOpenEventFlag, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenEventFlag, pName);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!pName)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    char name_copy[SCE_UID_NAMELEN + 1];
    const int name_length = copy_guest_string(caller->cpu->mem, pName, name_copy);
    if (name_length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (name_length > SCE_UID_NAMELEN)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_NAME_TOO_LONG);

    const SceUID uid = emuenv.kernel.get_next_uid();
    if (!emuenv.kernel.objects.open_event_flag_reference<EventFlag>(uid, [=](const EventFlag &evf) {
            return (evf.attr & SCE_KERNEL_ATTR_OPENABLE) && strncmp(evf.name, name_copy, sizeof(evf.name)) == 0;
        }))
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);

    return uid;
}

EXPORT(SceUID, sceKernelOpenMsgPipe, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenMsgPipe, pName);
    return open_by_name<MsgPipe>(emuenv, export_name, thread_id, pName, true);
}

EXPORT(SceUID, sceKernelOpenMutex, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenMutex, pName);
    return open_by_name<HeavyMutex>(emuenv, export_name, thread_id, pName);
}

EXPORT(int, sceKernelOpenMutex_089) {
    TRACY_FUNC(sceKernelOpenMutex_089);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceKernelOpenRWLock, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenRWLock, pName);
    return open_by_name<RWLock>(emuenv, export_name, thread_id, pName);
}

EXPORT(SceUID, sceKernelOpenSema, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenSema, pName);
    return open_by_name<Semaphore>(emuenv, export_name, thread_id, pName);
}

EXPORT(SceUID, sceKernelOpenSimpleEvent, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenSimpleEvent, pName);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const SceUID uid = open_by_name<SimpleEvent>(emuenv, export_name, thread_id, pName);
    if (uid < 0)
        return uid;
    // A delete that came first wins, as if the name wasn't found
    const SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(uid);
    if (!event || event->set_system_event(SCE_KERNEL_EVENT_OPEN, system_event_user_data(thread_id, *pid)) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    return uid;
}

EXPORT(SceUID, sceKernelOpenTimer, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenTimer, pName);
    return open_by_name<Timer>(emuenv, export_name, thread_id, pName);
}

EXPORT(int, sceKernelPollSema, SceUID semaid, int32_t needCount) {
    TRACY_FUNC(sceKernelPollSema, semaid, needCount);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaid);
    if (!semaphore) {
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    }
    return semaphore->poll(caller, needCount);
}

EXPORT(SceInt32, sceKernelPulseEvent, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data) {
    TRACY_FUNC(sceKernelPulseEvent, event_id, set_pattern, user_data);
    const SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse(set_pattern, user_data, false);
}

EXPORT(SceInt32, sceKernelRegisterCallbackToEvent, SceUID eventId, SceUID callbackId) {
    TRACY_FUNC(sceKernelRegisterCallbackToEvent, eventId, callbackId);
    return CALL_EXPORT(ksceKernelRegisterCallbackToEvent, eventId, callbackId, eventId);
}

EXPORT(int, sceKernelResumeThreadForVM, SceUID threadId) {
    TRACY_FUNC(sceKernelResumeThreadForVM, threadId);
    ThreadStatePtr thread;
    if (const int error = vm_target(emuenv, thread_id, threadId, thread))
        return RET_ERROR(error);
    const int count = thread->vm_resume();
    return count < 0 ? RET_ERROR(count) : count;
}

EXPORT(int, sceKernelSendSignal, SceUID target_thread_id) {
    TRACY_FUNC(sceKernelSendSignal, target_thread_id);
    if (target_thread_id == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(target_thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem) && &caller->cpu->mem != &thread->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return thread->send_signal();
}

EXPORT(SceInt32, sceKernelSetEvent, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data) {
    TRACY_FUNC(sceKernelSetEvent, event_id, set_pattern, user_data);
    const SimpleEventPtr event = emuenv.kernel.objects.find<SimpleEvent>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse(set_pattern, user_data, true);
}

EXPORT(SceInt32, sceKernelSetEventFlag, SceUID evfId, SceUInt32 bitPattern) {
    TRACY_FUNC(sceKernelSetEventFlag, evfId, bitPattern);
    const EventFlagPtr event = emuenv.kernel.objects.find<EventFlag>(evfId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->set(bitPattern);
}

EXPORT(SceUInt64, sceKernelSetTimerTimeWide, SceUID timer_handle, SceUInt64 time) {
    TRACY_FUNC(sceKernelSetTimerTimeWide, timer_handle, time);
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    const auto old_time = timer ? timer->set_time(time) : std::unexpected(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);

    // Like the time getters, an unknown timer gets all ones, which can't be taken for a time
    if (!old_time) {
        RET_ERROR(old_time.error());
        return std::numeric_limits<uint64_t>::max();
    }

    return *old_time;
}

EXPORT(int, sceKernelSignalCond, SceUID condid) {
    TRACY_FUNC(sceKernelSignalCond, condid);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::Any));
}

EXPORT(int, sceKernelSignalCondAll, SceUID condid) {
    TRACY_FUNC(sceKernelSignalCondAll, condid);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::All));
}

EXPORT(int, sceKernelSignalCondTo, SceUID condid, SceUID thread_target) {
    TRACY_FUNC(sceKernelSignalCondTo, condid, thread_target);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto condvar = threadmgr::find_process_sync_object<HeavyCond>(emuenv.kernel, *caller, condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!emuenv.kernel.get_thread(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::Specific, thread_target));
}

EXPORT(int, sceKernelSignalSema, SceUID semaid, int signal) {
    TRACY_FUNC(sceKernelSignalSema, semaid, signal);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SemaphorePtr semaphore = threadmgr::find_semaphore(emuenv.kernel, *caller, semaid);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return semaphore->signal(signal);
}

EXPORT(int, sceKernelStartTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelStartTimer, timer_handle);
    const TimerPtr timer = find_process_timer(emuenv, thread_id, timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return timer->start();
}

EXPORT(int, sceKernelStopTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelStopTimer, timer_handle);
    const TimerPtr timer = find_process_timer(emuenv, thread_id, timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return timer->stop();
}

EXPORT(int, sceKernelSuspendThreadForVM, SceUID threadId) {
    TRACY_FUNC(sceKernelSuspendThreadForVM, threadId);
    ThreadStatePtr thread;
    if (const int error = vm_target(emuenv, thread_id, threadId, thread))
        return RET_ERROR(error);
    const int count = thread->vm_suspend();
    return count < 0 ? RET_ERROR(count) : count;
}

EXPORT(int, sceKernelTryLockMutex, SceUID mutexid, int lock_count) {
    TRACY_FUNC(sceKernelTryLockMutex, mutexid, lock_count);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexid);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return mutex->try_acquire(thread->cpu->mem, thread, lock_count);
}

EXPORT(SceInt32, sceKernelTryLockReadRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelTryLockReadRWLock, lock_id);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->try_acquire_read(emuenv.kernel.get_thread(thread_id));
}

EXPORT(SceInt32, sceKernelTryLockWriteRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelTryLockWriteRWLock, lock_id);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->try_acquire_write(emuenv.kernel.get_thread(thread_id));
}

EXPORT(int, sceKernelUnlockMutex, SceUID mutexid, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockMutex, mutexid, unlock_count);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MutexPtr mutex = threadmgr::find_heavy_mutex(emuenv.kernel, *thread, mutexid);
    if (!mutex) {
        const Address lr = thread->cpu->get_lr();
        const auto mod = emuenv.kernel.find_module_by_addr(thread->cpu->mem, lr);
        const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
        LOG_ERROR("{}: unknown mutex {} for thread '{}' ({}) process {}, PC {}, LR {}, module {} at '{}' (start {})", export_name, log_hex(mutexid),
            thread->name, thread_id, process_id, log_hex(thread->cpu->get_pc()), log_hex(lr), mod ? mod->info.module_name : "<unknown>",
            mod ? mod->info.path : "<unknown>", mod ? log_hex(mod->info.start_entry.address()) : log_hex(0));
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    }
    return mutex->release(thread->cpu->mem, thread, unlock_count);
}

EXPORT(int, sceKernelUnlockReadRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelUnlockReadRWLock, lock_id);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->release_read(emuenv.kernel.get_thread(thread_id));
}

EXPORT(int, sceKernelUnlockWriteRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelUnlockWriteRWLock, lock_id);
    const RWLockPtr rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->release_write(emuenv.kernel.get_thread(thread_id));
}

EXPORT(SceInt32, sceKernelUnregisterCallbackFromEvent, SceUID eventId, SceUID callbackId) {
    TRACY_FUNC(sceKernelUnregisterCallbackFromEvent, eventId, callbackId);
    return CALL_EXPORT(ksceKernelUnregisterCallbackFromEvent, eventId, callbackId);
}

EXPORT(SceInt32, sceKernelUnregisterCallbackFromEventAll, SceUID eventId) {
    TRACY_FUNC(sceKernelUnregisterCallbackFromEventAll, eventId);
    return CALL_EXPORT(ksceKernelUnregisterCallbackFromEventAll, eventId);
}

EXPORT(int, sceKernelUnregisterThreadEventHandler) {
    TRACY_FUNC(sceKernelUnregisterThreadEventHandler);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitThreadEndCB_089) {
    TRACY_FUNC(sceKernelWaitThreadEndCB_089);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitThreadEnd_089) {
    TRACY_FUNC(sceKernelWaitThreadEnd_089);
    return UNIMPLEMENTED();
}

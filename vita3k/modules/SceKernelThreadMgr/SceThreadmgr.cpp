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
#include <modules/module_parent.h>

#include <kernel/callback.h>
#include <kernel/memory.h>
#include <kernel/multiple_events.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/types.h>
#include <packages/functions.h>
#include <util/time.h>

#include <chrono>
#include <deque>
#include <span>
#include <thread>
#include <utility>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceThreadmgr);

// The start of an info syscall. The user library passes the size of the info in a block, and that
// many bytes of the info are copied in before the UID is looked up. A NULL info copies nothing.
template <typename T>
static SceInt32 copy_info_in(const MemState &mem, Ptr<T> user_info, Ptr<const SceKernelInfoSizeOpt> user_opt, T &info, SceSize &size) {
    SceKernelInfoSizeOpt opt;
    if (!copy_from_guest(mem, &opt, user_opt.address(), sizeof(opt)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (!user_info)
        return SCE_KERNEL_OK;
    if (opt.size > sizeof(T))
        return SCE_KERNEL_ERROR_NO_MEMORY;
    if (!copy_from_guest(mem, &info, user_info.address(), opt.size))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    size = opt.size;
    return SCE_KERNEL_OK;
}

// The end of an info syscall. The bytes copied in go back, with the info in them when the call found
// it, and a failed copy replaces the result.
template <typename T>
static SceInt32 copy_info_out(const MemState &mem, Ptr<T> user_info, const T &info, SceSize size, SceInt32 result) {
    if (user_info && !copy_to_guest(mem, user_info.address(), &info, size))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result;
}

// The checks of an info call once its UID names an object, before the class of the object is checked
template <typename T>
static SceInt32 check_info(Ptr<T> user_info, const T &info) {
    if (!user_info)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (info.size > sizeof(T))
        return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
    return SCE_KERNEL_OK;
}

// Puts as much of full in info as the size word of info asks for
template <typename T>
static void fill_info(T &info, T full) {
    full.size = sizeof(T);
    memcpy(&info, &full, info.size);
}

// Writes a syscall output back to the guest, false when the app can't write it
template <typename T>
static bool copy_out(const MemState &mem, Ptr<T> out, const T &value) {
    return copy_to_guest(mem, out.address(), &value, sizeof(T));
}

// Copies the timeout of a wait in, which the wait works on and copy_timeout_out writes back. A NULL
// timeout is no timeout.
static bool copy_timeout_in(const MemState &mem, Ptr<SceUInt32> timeout, SceUInt32 &time_left) {
    time_left = 0;
    return !timeout || copy_from_guest(mem, &time_left, timeout.address(), sizeof(time_left));
}

// Writes the time left back to the timeout of a wait, false when the app can't write it
static bool copy_timeout_out(const MemState &mem, Ptr<SceUInt32> timeout, SceUInt32 time_left) {
    return !timeout || copy_out(mem, timeout, time_left);
}

// Tells if a create's option pointer is set but its struct can't be read.
template <typename T>
static bool is_unreadable(const MemState &mem, Ptr<T> opt) {
    return opt && !is_valid_addr_len(mem, opt.address(), sizeof(T));
}

EXPORT(int, __sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, Ptr<const char> name, unsigned int attr, Ptr<SceKernelCreateLwMutex_opt> opt) {
    TRACY_FUNC(__sceKernelCreateLwMutex, workarea, name, attr, opt);
    // The block of arguments past the fourth is copied before any check
    SceKernelCreateLwMutex_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const Ptr<SceKernelLwMutexOptParam> opt_param = block.opt_param;
    if (is_unreadable(emuenv.mem, opt_param))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (workarea.address() % 8)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ALIGNMENT);
    const int init_count = block.init_count;
    if (const SceInt32 error = LwMutex::check_create(attr, init_count, opt_param.get(emuenv.mem)))
        return RET_ERROR(error);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, 0, name_copy))
        return RET_ERROR(error);

    if (!is_valid_addr_len(emuenv.mem, workarea.address(), sizeof(SceKernelLwMutexWork)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const auto mutex = Ref<LwMutex>::make(attr, name_copy.data(), init_count, workarea);
    const SceUID uid = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    // The whole work area is written, with the creator as the owner of a count above 0
    const SceKernelLwMutexWork work = { .owner = init_count ? static_cast<std::uint32_t>(thread_id) : 0, .waitCount = 0, .lockCount = static_cast<std::uint32_t>(init_count), .attr = attr, .uid = uid, .unknown1 = {} };
    if (!copy_out(emuenv.mem, workarea, work)) {
        emuenv.kernel.objects.remove<LwMutex>(uid, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelCancelEvent, SceUID eventId, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelEvent, eventId, pNumWaitThreads);
    // The count reads 0 if the cancel fails, and is written after the cancel
    SceUInt32 count = 0;
    SceInt32 result;
    if (const EventRef event = emuenv.kernel.objects.find<Event>(eventId))
        result = event->cancel(pNumWaitThreads ? &count : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (pNumWaitThreads && !copy_out(emuenv.mem, pNumWaitThreads, count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelEventFlag, SceUID event_id, SceUInt pattern, Ptr<SceUInt32> num_wait_thread) {
    TRACY_FUNC(_sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
    // The count reads 0 if the cancel fails, and is written after the cancel
    SceUInt32 count = 0;
    SceInt32 result;
    if (const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(event_id))
        result = event->cancel(pattern, num_wait_thread ? &count : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    if (num_wait_thread && !copy_out(emuenv.mem, num_wait_thread, count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelEventWithSetPattern, SceUID eventId, SceUInt32 setPattern, Ptr<SceKernelCancelEventWithSetPattern_opt> pOpt) {
    TRACY_FUNC(_sceKernelCancelEventWithSetPattern, eventId, setPattern, pOpt);
    if (!pOpt)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceKernelCancelEventWithSetPattern_opt opt;
    if (!copy_from_guest(emuenv.mem, &opt, pOpt.address(), sizeof(opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The count reads 0 if the cancel fails, and is written after the cancel
    SceUInt32 count = 0;
    SceInt32 result;
    if (const EventRef event = emuenv.kernel.objects.find<Event>(eventId))
        result = event->cancel(setPattern, opt.userData, opt.pNumWaitThreads ? &count : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (opt.pNumWaitThreads && !copy_out(emuenv.mem, opt.pNumWaitThreads, count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelMsgPipe, SceUID msgPipeId, Ptr<SceUInt32> pNumSendWaitThreads, Ptr<SceUInt32> pNumReceiveWaitThreads) {
    TRACY_FUNC(_sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
    // The counts read 0 if the cancel fails, and are written after the cancel. A send count that
    // can't be written ends the call before the receive count is written.
    SceUInt32 send_count = 0;
    SceUInt32 receive_count = 0;
    SceInt32 result;
    if (const MsgPipeRef msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId))
        result = msgpipe->cancel(pNumSendWaitThreads ? &send_count : nullptr, pNumReceiveWaitThreads ? &receive_count : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    if (pNumSendWaitThreads && !copy_out(emuenv.mem, pNumSendWaitThreads, send_count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (pNumReceiveWaitThreads && !copy_out(emuenv.mem, pNumReceiveWaitThreads, receive_count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelMutex, SceUID mutexId, SceInt32 newCount, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
    // The count reads 0 if the cancel fails, and is written after the cancel
    SceUInt32 count = 0;
    SceInt32 result;
    if (const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexId))
        result = mutex->cancel(*emuenv.kernel.get_thread(thread_id), newCount, pNumWaitThreads ? &count : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    if (pNumWaitThreads && !copy_out(emuenv.mem, pNumWaitThreads, count))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelRWLock, SceUID rwLockId, Ptr<SceUInt32> pNumReadWaitThreads, Ptr<SceUInt32> pNumWriteWaitThreads, SceInt32 flag) {
    TRACY_FUNC(_sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
    // The counts read 0 if the cancel fails, and are written after the cancel
    SceUInt32 read_count = 0;
    SceUInt32 write_count = 0;
    SceInt32 result;
    // The flag is checked once the UID names an object, before its class is
    if (!emuenv.kernel.objects.find(rwLockId))
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    // Only 0 and 1 are flags, compared as unsigned
    else if (static_cast<SceUInt32>(flag) > SCE_KERNEL_RW_LOCK_CANCEL_WITH_WRITE_LOCK)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else if (const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(rwLockId))
        result = rwlock->cancel(*emuenv.kernel.get_thread(thread_id), &read_count, &write_count, flag);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    // A read count that can't be written ends the call before the write count is written
    if (pNumReadWaitThreads && !copy_to_guest(emuenv.mem, pNumReadWaitThreads.address(), &read_count, sizeof(read_count)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (pNumWriteWaitThreads && !copy_to_guest(emuenv.mem, pNumWriteWaitThreads.address(), &write_count, sizeof(write_count)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelCancelSema, SceUID semaId, SceInt32 setCount, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelSema, semaId, setCount, pNumWaitThreads);
    // The count reads 0 if the cancel fails, and is written after the cancel
    SceUInt32 count = 0;
    const SemaphoreRef semaphore = emuenv.kernel.objects.find<Semaphore>(semaId);
    const int result = semaphore ? semaphore->cancel(setCount, &count) : RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    if (pNumWaitThreads && !copy_to_guest(emuenv.mem, pNumWaitThreads.address(), &count, sizeof(count)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelCancelTimer, SceUID timerId, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(_sceKernelCancelTimer, timerId, pNumWaitThreads);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timerId);
    // The count reads 0 if the cancel fails
    SceUInt32 count = 0;
    SceInt32 result = timer ? timer->cancel(&count) : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;
    // The bytes before the first unmapped page are written, and a failed write replaces the result
    if (pNumWaitThreads && !copy_to_guest(emuenv.mem, pNumWaitThreads.address(), &count, sizeof(count)))
        result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceUID, _sceKernelCreateCond, Ptr<const char> pName, SceUInt32 attr, SceUID mutexId, Ptr<const SceKernelCondOptParam> pOptParam) {
    TRACY_FUNC(_sceKernelCreateCond, pName, attr, mutexId, pOptParam);
    // The option's size word is copied before any check
    SceKernelCondOptParam option{};
    if (pOptParam && !copy_from_guest(emuenv.mem, &option, pOptParam.address(), sizeof(option)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, 0, name))
        return RET_ERROR(error);
    // The mutex is looked up before the other arguments are checked
    const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexId);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    // Only an app built for system software older than 2.10 can make an openable condition variable
    if (attr & SCE_KERNEL_ATTR_OPENABLE) {
        const SceProcessParam *const param = emuenv.kernel.process_param.get(emuenv.mem);
        if (!param || param->fw_version >= 0x02100000)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    }
    if (const SceInt32 error = Condvar::check_create(attr & ~SCE_KERNEL_ATTR_OPENABLE, option.size))
        return RET_ERROR(error);

    const auto condvar = Ref<HeavyCond>::make(attr, name.data(), mutex);
    if (!mutex->add_condition(*condvar))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return emuenv.kernel.objects.add(condvar, emuenv.kernel.get_next_uid());
}

EXPORT(SceUID, _sceKernelCreateEventFlag, Ptr<const char> pName, SceUInt32 attr, SceUInt32 initPattern, Ptr<const SceKernelEventFlagOptParam> pOptParam) {
    TRACY_FUNC(_sceKernelCreateEventFlag, pName, attr, initPattern, pOptParam);
    if (is_unreadable(emuenv.mem, pOptParam))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, attr, name))
        return RET_ERROR(error);
    if (const SceInt32 error = EventFlag::check_create(attr, pOptParam.get(emuenv.mem)))
        return RET_ERROR(error);

    const auto event = Ref<EventFlag>::make(attr, name.data(), initPattern);
    return emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<const char> name, SceUInt attr, Ptr<SceKernelCreateLwCond_opt> opt) {
    TRACY_FUNC(_sceKernelCreateLwCond, workarea, name, attr, opt);
    // The block of arguments past the fourth, then the work area of the lightweight mutex and the
    // option's size word it points to, are copied before any check
    SceKernelCreateLwCond_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceKernelLwMutexWork mutex_work;
    if (block.workarea_mutex && !copy_from_guest(emuenv.mem, &mutex_work, block.workarea_mutex.address(), sizeof(mutex_work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceKernelLwCondOptParam option{};
    if (block.opt_param && !copy_from_guest(emuenv.mem, &option, block.opt_param.address(), sizeof(option)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, 0, name_copy))
        return RET_ERROR(error);
    if (!block.workarea_mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceUID assoc_mutex_uid = mutex_work.uid;
    if (const SceInt32 error = Condvar::check_create(attr, option.size))
        return RET_ERROR(error);
    const Ref<LwMutex> mutex = emuenv.kernel.objects.find<LwMutex>(assoc_mutex_uid);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);

    const auto condvar = Ref<LwCond>::make(attr, name_copy.data(), mutex, workarea);
    if (!mutex->add_condition(*condvar))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);
    const SceUID uid = emuenv.kernel.objects.add(condvar, emuenv.kernel.get_next_uid());
    // The whole work area is written, and a failed write deletes the new condition variable
    const SceKernelLwCondWork work = { .uid = uid, .lwMutexUid = assoc_mutex_uid, .unknown = {} };
    if (!copy_out(emuenv.mem, workarea, work)) {
        emuenv.kernel.objects.remove<LwCond>(uid, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(SceUID, _sceKernelCreateMsgPipeWithLR, Ptr<const char> name, SceUInt32 type, SceUInt32 attr, Ptr<const SceKernelCreateMsgPipeWithLROpt> pOpt) {
    TRACY_FUNC(_sceKernelCreateMsgPipeWithLR, name, type, attr, pOpt);
    // The block, then the whole option whatever its size word says, then the first 0x20 bytes of the
    // name are copied before any check. The caller's return address isn't read.
    SceKernelCreateMsgPipeWithLROpt block;
    if (!copy_from_guest(emuenv.mem, &block, pOpt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceKernelCreateMsgPipeOpt opt{};
    if (block.opt && !copy_from_guest(emuenv.mem, &opt, block.opt.address(), sizeof(opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = MsgPipe::check_create(type, attr, block.size, opt.size))
        return RET_ERROR(error);

    const auto msgpipe = Ref<MsgPipe>::make(attr, name_copy.data(), block.size, thread_id);
    return emuenv.kernel.objects.add(msgpipe, emuenv.kernel.get_next_uid());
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

EXPORT(int, _sceKernelCreateMutex, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(_sceKernelCreateMutex, name, attr, init_count, opt_param);
    if (is_unreadable(emuenv.mem, opt_param))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelMutexOptParam *opt = opt_param.get(emuenv.mem);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = Mutex::check_create(attr, init_count, opt, false))
        return RET_ERROR(error);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    int ceiling = SCE_KERNEL_LOWEST_PRIORITY_KERNEL;
    if (attr & SCE_KERNEL_MUTEX_ATTR_CEILING) {
        ceiling = resolve_priority(opt->ceilingPriority, *thread);
        // A creator that takes the mutex at once can't have a base priority below its ceiling
        if (ceiling < 0 || (init_count > 0 && ceiling > thread->get_base_priority()))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    }

    const auto mutex = Ref<Mutex>::make(attr, name_copy.data(), init_count, thread, ceiling);
    const SceUID uid = emuenv.kernel.objects.add(mutex, emuenv.kernel.get_next_uid());
    // A mutex that isn't added is given back by its creator
    if (uid < 0)
        mutex->release_if_owned_by(*thread);
    return uid;
}

EXPORT(SceUID, _sceKernelCreateRWLock, Ptr<const char> name, SceUInt32 attr, Ptr<const SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(_sceKernelCreateRWLock, name, attr, opt_param);
    // The option's size word is copied before any check
    SceSize opt_size = 0;
    if (opt_param && !copy_from_guest(emuenv.mem, &opt_size, opt_param.address(), sizeof(opt_size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = RWLock::check_create(attr, opt_size))
        return RET_ERROR(error);

    const auto rwlock = Ref<RWLock>::make(attr, name_copy.data());
    return emuenv.kernel.objects.add(rwlock, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateSema, Ptr<const char> name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt) {
    TRACY_FUNC(_sceKernelCreateSema, name, attr, initVal, opt);
    // The block of arguments past the third is copied before any check
    SceKernelCreateSema_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt32 max_val = block.maxVal;
    const Ptr<SceKernelSemaOptParam> option = block.option;
    if (is_unreadable(emuenv.mem, option))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = Semaphore::check_create(attr, initVal, max_val, option.get(emuenv.mem)))
        return RET_ERROR(error);

    const auto semaphore = Ref<Semaphore>::make(attr, name_copy.data(), initVal, max_val);
    return emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateSema_16XX, Ptr<const char> name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt) {
    TRACY_FUNC(_sceKernelCreateSema_16XX, name, attr, initVal, opt);
    // The block of arguments past the third is copied before any check
    SceKernelCreateSema_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt32 max_val = block.maxVal;
    // Then the option's size word
    SceSize opt_size = 0;
    if (block.option && !copy_from_guest(emuenv.mem, &opt_size, block.option.address(), sizeof(opt_size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    // This create also takes SUSPEND_ENDS_WAITS and a maximum of 0, and checks the option size before
    // the counts
    if (attr & ~(SCE_KERNEL_ATTR_TH_PRIO | SCE_KERNEL_ATTR_OPENABLE | SCE_KERNEL_ATTR_SUSPEND_ENDS_WAITS))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    if (opt_size > sizeof(SceKernelSemaOptParam))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    if (initVal < 0 || max_val < 0 || initVal > max_val)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_COUNT);

    const auto semaphore = Ref<Semaphore>::make(attr, name_copy.data(), initVal, max_val);
    return emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
}

EXPORT(SceUID, _sceKernelCreateSimpleEvent, Ptr<const char> name, SceUInt32 attr, SceUInt32 init_pattern, Ptr<const SceKernelSimpleEventOptParam> pOptParam) {
    TRACY_FUNC(_sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
    if (is_unreadable(emuenv.mem, pOptParam))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = SimpleEvent::check_create(attr, init_pattern, pOptParam.get(emuenv.mem)))
        return RET_ERROR(error);

    const auto event = Ref<SimpleEvent>::make(attr, name_copy.data(), init_pattern, thread_id);
    return emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelCreateTimer, Ptr<const char> name, SceUInt32 attr, Ptr<const uint32_t> opt_params) {
    TRACY_FUNC(_sceKernelCreateTimer, name, attr, opt_params);
    SceSize opt_size = 0;
    if (opt_params && !copy_from_guest(emuenv.mem, &opt_size, opt_params.address(), sizeof(opt_size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (const SceInt32 error = Timer::check_create(attr, opt_size))
        return RET_ERROR(error);

    const auto timer = Ref<Timer>::make(emuenv.kernel.timers, attr, name_copy.data(), thread_id);
    return emuenv.kernel.objects.add(timer, emuenv.kernel.get_next_uid());
}

EXPORT(int, _sceKernelDeleteLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelDeleteLwCond, workarea);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // The work area is copied in, and goes back after the delete whether it worked or not
    SceKernelLwCondWork work{};
    if (!copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result = SCE_KERNEL_OK;
    if (emuenv.kernel.objects.remove<LwCond>(work.uid, thread_id)) {
        work.uid = SCE_UID_INVALID_UID;
        work.lwMutexUid = SCE_UID_INVALID_UID;
    } else {
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    }
    if (!copy_out(emuenv.mem, workarea, work))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

// Finds the lightweight mutex of a work area by the UID in it, or returns why a kernel call can't
static SceInt32 find_lw_mutex(EmuEnvState &emuenv, Ptr<SceKernelLwMutexWork> workarea, Ref<LwMutex> &mutex) {
    if (!workarea)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (!is_valid_addr_len(emuenv.mem, workarea.address(), sizeof(SceKernelLwMutexWork)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    mutex = emuenv.kernel.objects.find<LwMutex>(workarea.get(emuenv.mem)->uid);
    if (!mutex)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID;
    // A copy of the work area names the mutex but isn't its work area
    if (mutex->workarea != workarea)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelDeleteLwMutex, Ptr<SceKernelLwMutexWork> workarea) {
    TRACY_FUNC(_sceKernelDeleteLwMutex, workarea);
    Ref<LwMutex> mutex;
    if (const SceInt32 error = find_lw_mutex(emuenv, workarea, mutex))
        return RET_ERROR(error);
    if (!emuenv.kernel.objects.remove<LwMutex>(mutex->uid, thread_id))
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

// The info of the callback with this UID, in info
static SceInt32 callback_info(KernelState &kernel, SceUID uid, Ptr<SceKernelCallbackInfo> user_info, SceKernelCallbackInfo &info) {
    const Ref<KernelObject> object = kernel.objects.find(uid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const CallbackRef cb = ref_cast<Callback>(object);
    if (!cb)
        return SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID;
    const ThreadStateRef owner = kernel.get_thread(cb->thread_id);
    if (!owner)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;

    const Callback::Notification pending = owner->callback_notifications(*cb);

    SceKernelCallbackInfo full{};
    std::ranges::copy(cb->name, full.name);
    full.attr = 0;
    full.threadId = cb->thread_id;
    full.callbackFunc = cb->cb_func;
    // A notify through an event reads SCE_UID_INVALID_UID too, like a direct one
    full.notifyId = pending.notifier_id != 0 ? SCE_UID_INVALID_UID : 0;
    full.notifyCount = static_cast<SceInt32>(pending.count);
    full.notifyArg = pending.arg;
    full.pCommon = cb->userdata;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.callbackId = uid;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetCallbackInfo, SceUID callbackId, Ptr<SceKernelCallbackInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetCallbackInfo, callbackId, pInfo, pOpt);
    SceKernelCallbackInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, callback_info(emuenv.kernel, callbackId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the condition variable with this UID, in info
static SceInt32 cond_info(KernelState &kernel, SceUID uid, Ptr<SceKernelCondInfo> user_info, SceKernelCondInfo &info) {
    const Ref<KernelObject> object = kernel.objects.find(uid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_COND_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<HeavyCond> found = ref_cast<HeavyCond>(object);
    SceKernelCondInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_COND_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.condId = uid;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetCondInfo, SceUID condId, Ptr<SceKernelCondInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetCondInfo, condId, pInfo, pOpt);
    SceKernelCondInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, cond_info(emuenv.kernel, condId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the event flag with this UID, in info
static SceInt32 event_flag_info(KernelState &kernel, SceUID uid, Ptr<SceKernelEventFlagInfo> user_info, SceKernelEventFlagInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_EVF_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<EventFlag> found = ref_cast<EventFlag>(object);
    SceKernelEventFlagInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_EVF_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.evfId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetEventFlagInfo, SceUID evfId, Ptr<SceKernelEventFlagInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetEventFlagInfo, evfId, pInfo, pOpt);
    SceKernelEventFlagInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, event_flag_info(emuenv.kernel, evfId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the simple event with this UID, in info
static SceInt32 event_info(KernelState &kernel, SceUID uid, Ptr<SceKernelEventInfo> user_info, SceKernelEventInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<Event> found = ref_cast<Event>(object);
    SceKernelEventInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.eventId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetEventInfo, SceUID eventId, Ptr<SceKernelEventInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetEventInfo, eventId, pInfo, pOpt);
    SceKernelEventInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, event_info(emuenv.kernel, eventId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceInt32, _sceKernelGetEventPattern, SceUID event_id, Ptr<SceUInt32> get_pattern) {
    TRACY_FUNC(_sceKernelGetEventPattern, event_id, get_pattern);
    // The pattern reads 0 if the call fails, and is written after it
    SceUInt32 pattern = 0;
    SceInt32 result = SCE_KERNEL_OK;
    const EventRef event = emuenv.kernel.objects.find<Event>(event_id);
    if (!event || event->get_pattern(pattern) != SCE_KERNEL_OK)
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    else if (!get_pattern)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (get_pattern && !copy_out(emuenv.mem, get_pattern, pattern))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelGetLwCondInfo, Ptr<SceKernelLwCondWork> workarea, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(_sceKernelGetLwCondInfo, workarea, pInfo);
    SceKernelLwCondWork work;
    if (workarea && !copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The whole struct is read in and goes back, whatever size the game asked for
    SceKernelLwCondInfo info{};
    if (pInfo && !copy_from_guest(emuenv.mem, &info, pInfo.address(), sizeof(info)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // The size is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(work.uid);
    if (!object)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!pInfo)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (info.size > sizeof(info))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    const Ref<LwCond> condvar = ref_cast<LwCond>(object);
    SceKernelLwCondInfo full;
    if (!condvar || condvar->info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    full.size = sizeof(full);
    memcpy(&info, &full, info.size);
    // The UID from the work area, whatever size the game asked for
    info.uid = work.uid;
    if (!copy_to_guest(emuenv.mem, pInfo.address(), &info, sizeof(info)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

// The info of the lightweight condition variable with this UID, in info
static SceInt32 lw_cond_info(KernelState &kernel, SceUID uid, Ptr<SceKernelLwCondInfo> user_info, SceKernelLwCondInfo &info) {
    const Ref<KernelObject> object = kernel.objects.find(uid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<LwCond> found = ref_cast<LwCond>(object);
    SceKernelLwCondInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.uid = uid;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetLwCondInfoById, SceUID lwCondId, Ptr<SceKernelLwCondInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetLwCondInfoById, lwCondId, pInfo, pOpt);
    SceKernelLwCondInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, lw_cond_info(emuenv.kernel, lwCondId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the lightweight mutex with this UID, in info
static SceInt32 lw_mutex_info(KernelState &kernel, const MemState &mem, SceUID uid, Ptr<SceKernelLwMutexInfo> user_info, SceKernelLwMutexInfo &info) {
    const Ref<KernelObject> object = kernel.objects.find(uid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<LwMutex> found = ref_cast<LwMutex>(object);
    if (!found)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID;
    // A work area that can't be read leaves the info as it was
    SceKernelLwMutexInfo full;
    if (const SceInt32 error = found->info(mem, full))
        return error;
    // An owner word above 0 without bit 30 is no user UID, so the owner lookup fails and the info stays as it was
    if (full.currentOwnerId > 0 && !(full.currentOwnerId & 0x40000000))
        return SCE_KERNEL_ERROR_INVALID_UID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.uid = uid;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetLwMutexInfoById, SceUID lightweight_mutex_id, Ptr<SceKernelLwMutexInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetLwMutexInfoById, lightweight_mutex_id, pInfo, pOpt);
    SceKernelLwMutexInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, lw_mutex_info(emuenv.kernel, emuenv.mem, lightweight_mutex_id, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the message pipe with this UID, in info
static SceInt32 msg_pipe_info(KernelState &kernel, SceUID uid, Ptr<SceKernelMppInfo> user_info, SceKernelMppInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<MsgPipe> found = ref_cast<MsgPipe>(object);
    SceKernelMppInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.mppId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetMsgPipeInfo, SceUID msgPipeId, Ptr<SceKernelMppInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetMsgPipeInfo, msgPipeId, pInfo, pOpt);
    SceKernelMppInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, msg_pipe_info(emuenv.kernel, msgPipeId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the mutex with this UID, in info
static SceInt32 mutex_info(KernelState &kernel, SceUID uid, Ptr<SceKernelMutexInfo> user_info, SceKernelMutexInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<Mutex> found = ref_cast<Mutex>(object);
    SceKernelMutexInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.mutexId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetMutexInfo, SceUID mutexId, Ptr<SceKernelMutexInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetMutexInfo, mutexId, pInfo, pOpt);
    SceKernelMutexInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, mutex_info(emuenv.kernel, mutexId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the reader/writer lock with this UID, in info
static SceInt32 rwlock_info(KernelState &kernel, SceUID uid, Ptr<SceKernelRWLockInfo> user_info, SceKernelRWLockInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<RWLock> found = ref_cast<RWLock>(object);
    SceKernelRWLockInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.rwLockId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelGetRWLockInfo, SceUID rwlockId, Ptr<SceKernelRWLockInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetRWLockInfo, rwlockId, pInfo, pOpt);
    SceKernelRWLockInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, rwlock_info(emuenv.kernel, rwlockId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The info of the semaphore with this UID, in info
static SceInt32 sema_info(KernelState &kernel, SceUID uid, Ptr<SceKernelSemaInfo> user_info, SceKernelSemaInfo &info) {
    SceUInt32 uid_attr = 0;
    const Ref<KernelObject> object = kernel.objects.find(uid, uid_attr);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const Ref<Semaphore> found = ref_cast<Semaphore>(object);
    SceKernelSemaInfo full;
    if (!found || found->info(full) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID;
    fill_info(info, full);
    // The UID the app used, whatever size it asked for
    info.semaId = uid;
    info.attr |= uid_attr;
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetSemaInfo, SceUID semaId, Ptr<SceKernelSemaInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetSemaInfo, semaId, pInfo, pOpt);
    SceKernelSemaInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, sema_info(emuenv.kernel, semaId, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// The four cores are active, and a syscall gets the mask in the bits of the affinity masks
constexpr SceUInt32 SYSTEM_ACTIVE_CPU_MASK = 0xF << 16;

// The counters of each core stay 0, since Vita3K counts neither thread switches nor idle time
static SceInt32 system_info(Ptr<SceKernelSystemInfo> user_info, SceKernelSystemInfo &info) {
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    SceKernelSystemInfo full{};
    full.activeCpuMask = SYSTEM_ACTIVE_CPU_MASK;
    fill_info(info, full);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetSystemInfo, Ptr<SceKernelSystemInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetSystemInfo, pInfo, pOpt);
    SceKernelSystemInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, system_info(pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// A NULL time is refused before the time is read
EXPORT(int, _sceKernelGetSystemTime, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(_sceKernelGetSystemTime, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceKernelSysClock now = util::steady_time_us();
    if (!copy_to_guest(emuenv.mem, time.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

// Returns the error for copying in the bytes a ForVM register block's first word gives, or 0
template <typename T>
static int vm_block_copy_error(const MemState &mem, Ptr<T> block) {
    if (!block)
        return 0;
    // libkernel reads the size word in user mode, so on the console the app faults there instead
    if (!is_valid_addr_len(mem, block.address(), sizeof(SceSize)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    const SceSize size = block.get(mem)->size;
    if (size > sizeof(T))
        return SCE_KERNEL_ERROR_NO_MEMORY;
    if (!is_valid_addr_len(mem, block.address(), size))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return 0;
}

// Returns the error for a ForVM context call's thread ID that is the caller or names no object, or 0
static int vm_uid_error(EmuEnvState &emuenv, SceUID thread_id, SceUID target_id) {
    if (target_id == thread_id)
        return SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
    // Any object's UID gets past this, the thread lookup comes after the block checks
    if (!emuenv.kernel.objects.find(target_id))
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    return 0;
}

// Returns the error for ForVM register blocks whose first word isn't their size, or 0
static int vm_block_words_error(const SceKernelThreadCpuRegisterInfo *cpu, const SceKernelThreadVfpRegisterInfo *vfp) {
    if ((cpu && cpu->size != sizeof(*cpu)) || (vfp && vfp->size != sizeof(*vfp)))
        return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
    return 0;
}

// Finds the VM thread a ForVM call acts on. Returns 0 or the error.
static int vm_thread(EmuEnvState &emuenv, SceUID target_id, ThreadStateRef &thread) {
    thread = emuenv.kernel.get_thread(target_id);
    if (!thread)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!(thread->thread_attr & SCE_KERNEL_THREAD_ATTR_VM))
        return SCE_KERNEL_ERROR_ILLEGAL_PERMISSION;
    return 0;
}

// Finds the thread a ForVM suspend or resume acts on, which may not be the caller. Returns 0 or the error.
static int vm_target(EmuEnvState &emuenv, SceUID thread_id, SceUID target_id, ThreadStateRef &thread) {
    if (target_id == thread_id)
        return SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
    return vm_thread(emuenv, target_id, thread);
}

EXPORT(int, _sceKernelGetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(_sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    if (const int error = vm_block_copy_error(emuenv.mem, pCpuRegisterInfo))
        return RET_ERROR(error);
    if (const int error = vm_block_copy_error(emuenv.mem, pVfpRegisterInfo))
        return RET_ERROR(error);
    SceKernelThreadCpuRegisterInfo *infoCpu = pCpuRegisterInfo.get(emuenv.mem);
    SceKernelThreadVfpRegisterInfo *infoVfp = pVfpRegisterInfo.get(emuenv.mem);
    if (const int error = vm_uid_error(emuenv, thread_id, threadId))
        return RET_ERROR(error);
    if (const int error = vm_block_words_error(infoCpu, infoVfp))
        return RET_ERROR(error);
    ThreadStateRef thread;
    if (const int error = vm_thread(emuenv, threadId, thread))
        return RET_ERROR(error);

    if (const SceInt32 error = thread->get_vm_context(infoCpu, infoVfp))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetThreadCpuAffinityMask, SceUID thid) {
    TRACY_FUNC(_sceKernelGetThreadCpuAffinityMask, thid);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thid ? thid : thread_id);

    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return thread->info().currentCpuAffinityMask;
}

EXPORT(int, _sceKernelGetThreadEventInfo) {
    TRACY_FUNC(_sceKernelGetThreadEventInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelGetThreadExitStatus, SceUID thid, Ptr<SceInt32> pExitStatus) {
    TRACY_FUNC(_sceKernelGetThreadExitStatus, thid, pExitStatus);
    if (thid == 0 || thid == thread_id)
        return SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
    // The status pointer is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(thid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!pExitStatus)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    const ThreadStateRef thread = ref_cast<ThreadState>(object);
    if (!thread)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    const SceKernelThreadInfo info = thread->info();
    if (info.status != SCE_KERNEL_THREAD_STATUS_DORMANT)
        return SCE_KERNEL_ERROR_NOT_DORMANT;
    // A thread that never started has no exit status yet
    if (info.exitStatus == static_cast<SceInt32>(SCE_KERNEL_ERROR_DORMANT))
        return SCE_KERNEL_ERROR_DORMANT;
    if (!copy_to_guest(emuenv.mem, pExitStatus.address(), &info.exitStatus, sizeof(info.exitStatus)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return 0;
}

// The info of the thread with this UID, in info
static SceInt32 thread_info(KernelState &kernel, SceUID uid, Ptr<SceKernelThreadInfo> user_info, SceKernelThreadInfo &info) {
    const Ref<KernelObject> object = kernel.objects.find(uid);
    if (!object)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (const SceInt32 error = check_info(user_info, info))
        return error;
    const ThreadStateRef thread = ref_cast<ThreadState>(object);
    if (!thread)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    fill_info(info, thread->info());
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetThreadInfo, SceUID threadId, Ptr<SceKernelThreadInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetThreadInfo, threadId, pInfo, pOpt);
    STUBBED("STUB");
    SceKernelThreadInfo info{};
    SceSize size = 0;
    if (const SceInt32 error = copy_info_in(emuenv.mem, pInfo, pOpt, info, size))
        return RET_ERROR(error);
    // 0 is the calling thread
    const SceInt32 result = copy_info_out(emuenv.mem, pInfo, info, size, thread_info(emuenv.kernel, threadId ? threadId : thread_id, pInfo, info));
    return result < 0 ? RET_ERROR(result) : result;
}

// Fills only the caller's core, the other entries keep what the caller passed since Vita3K doesn't know what those cores run
EXPORT(SceInt32, _sceKernelGetThreadRunStatus, SceKernelThreadRunStatus *status, const SceSize *size) {
    TRACY_FUNC(_sceKernelGetThreadRunStatus, status, size);
    if (!status || !size)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (*size > sizeof(*status))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const SceKernelThreadInfo info = emuenv.kernel.get_thread(thread_id)->info();
    SceKernelThreadRunStatus record{};
    memcpy(&record, status, *size);
    record.size = sizeof(record);
    record.cpuInfo[info.lastExecutedCpuId] = { info.processId, thread_id, info.currentPriority };
    memcpy(status, &record, *size);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetTimerBase, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(_sceKernelGetTimerBase, timer_handle, time);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!time)
        return RET_ERROR(timer ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    // The base reads 0 when the call fails and while the timer is stopped
    uint64_t base = 0;
    SceInt32 result = timer ? timer->get_base(base) : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;
    const SceKernelSysClock value = base ? emuenv.kernel.process_time_at(base) : 0;
    if (!copy_to_guest(emuenv.mem, time.address(), &value, sizeof(value)))
        result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceInt32, _sceKernelGetTimerEventRemainingTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(_sceKernelGetTimerEventRemainingTime, timer_handle, time);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!time)
        return RET_ERROR(timer ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    // The time reads 0 when the call fails
    uint64_t left = 0;
    SceInt32 result = timer ? timer->remaining_time(left) : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;
    if (!copy_to_guest(emuenv.mem, time.address(), &left, sizeof(left)))
        result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceInt32, _sceKernelGetTimerInfo, SceUID timer_handle, Ptr<SceKernelTimerInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt) {
    TRACY_FUNC(_sceKernelGetTimerInfo, timer_handle, pInfo, pOpt);
    SceKernelInfoSizeOpt opt;
    if (!copy_from_guest(emuenv.mem, &opt, pOpt.address(), sizeof(opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceUInt32 uid_attr = 0;
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle, uid_attr);
    if (!pInfo)
        return RET_ERROR(timer ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    if (opt.size > sizeof(SceKernelTimerInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    // The info is read in for the size the user library passed, and the size word read decides how
    // much of the timer's info replaces it before the same bytes go back
    SceKernelTimerInfo info{};
    if (!copy_from_guest(emuenv.mem, &info, pInfo.address(), opt.size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceKernelTimerInfo full;
    if (!timer || timer->timer_info(full) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    if (info.size > sizeof(info))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    // A running timer's base is the process time it counts from
    if (full.active)
        full.baseTime = emuenv.kernel.process_time_at(full.baseTime);
    full.size = sizeof(full);
    full.timerId = timer_handle;
    full.attr |= uid_attr;
    memcpy(&info, &full, info.size);
    if (!copy_to_guest(emuenv.mem, pInfo.address(), &info, opt.size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelGetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(_sceKernelGetTimerTime, timer_handle, time);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!time)
        return RET_ERROR(timer ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    // The time reads 0 when the call fails
    uint64_t count = 0;
    SceInt32 result = timer ? timer->get_time(count) : SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;
    if (!copy_to_guest(emuenv.mem, time.address(), &count, sizeof(count)))
        result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, _sceKernelLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout, SceInt32 callbacks) {
    TRACY_FUNC(_sceKernelLockLwMutex, workarea, lock_count, ptimeout, callbacks);
    SceUInt32 timeout;
    if (!copy_timeout_in(emuenv.mem, ptimeout, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    Ref<LwMutex> mutex;
    SceInt32 result = find_lw_mutex(emuenv, workarea, mutex);
    if (result)
        result = RET_ERROR(result);
    else
        result = mutex->lock(*emuenv.kernel.get_thread(thread_id), lock_count, ptimeout ? &timeout : nullptr, callbacks != 0);
    if (!copy_timeout_out(emuenv.mem, ptimeout, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockMutex, mutexid, lock_count, timeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexid))
        result = mutex->acquire(*emuenv.kernel.get_thread(thread_id), lock_count, timeout ? &time_left : nullptr, false);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockMutexCB, SceUID mutexId, SceInt32 lockCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexId))
        result = mutex->acquire(*emuenv.kernel.get_thread(thread_id), lockCount, pTimeout ? &time_left : nullptr, true);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockReadRWLock, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockReadRWLock, lock_id, timeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id))
        result = rwlock->acquire(*emuenv.kernel.get_thread(thread_id), false, timeout ? &time_left : nullptr, false);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockReadRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockReadRWLockCB, lock_id, timeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id))
        result = rwlock->acquire(*emuenv.kernel.get_thread(thread_id), false, timeout ? &time_left : nullptr, true);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockWriteRWLock, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockWriteRWLock, lock_id, timeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id))
        result = rwlock->acquire(*emuenv.kernel.get_thread(thread_id), true, timeout ? &time_left : nullptr, false);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelLockWriteRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelLockWriteRWLockCB, lock_id, timeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id))
        result = rwlock->acquire(*emuenv.kernel.get_thread(thread_id), true, timeout ? &time_left : nullptr, true);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelPMonThreadGetCounter) {
    TRACY_FUNC(_sceKernelPMonThreadGetCounter);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelPollEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<SceUInt64> user_data) {
    TRACY_FUNC(_sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
    // The values a poll doesn't write read 0, and are written after the poll. A pattern that can't
    // be written ends the call before the user data is written.
    SceUInt32 pattern = 0;
    SceUInt64 data = 0;
    SceInt32 result;
    if (const EventRef event = emuenv.kernel.objects.find<Event>(event_id))
        result = event->poll(bit_pattern, result_pattern ? &pattern : nullptr, user_data ? &data : nullptr);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (result_pattern && !copy_out(emuenv.mem, result_pattern, pattern))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (user_data && !copy_out(emuenv.mem, user_data, data))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelPollEventFlag, SceUID event_id, unsigned int flags, unsigned int wait, Ptr<unsigned int> outBits) {
    TRACY_FUNC(_sceKernelPollEventFlag, event_id, flags, wait, outBits);
    // The bits read 0 unless the poll gets to check them, and are written after the poll
    unsigned int bits = 0;
    const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(event_id);
    const int result = event ? event->poll(thread_id, flags, wait, &bits) : RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    if (outBits && !copy_to_guest(emuenv.mem, outBits.address(), &bits, sizeof(bits)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelPulseEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, const SceKernelEventNotifyOpt *opt) {
    TRACY_FUNC(_sceKernelPulseEventWithNotifyCallback, event_id, set_pattern, opt);
    if (!opt)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const EventRef event = emuenv.kernel.objects.find<Event>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse_and_notify(set_pattern, opt->user_data, false, opt->notify_arg);
}

// The modes each kind of message pipe call takes
constexpr SceUInt32 MSG_PIPE_SEND_MODES = SCE_KERNEL_MSG_PIPE_MODE_FULL | SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT;
constexpr SceUInt32 MSG_PIPE_RECEIVE_MODES = MSG_PIPE_SEND_MODES | SCE_KERNEL_MSG_PIPE_MODE_DONT_REMOVE;
constexpr SceUInt32 MSG_PIPE_TRY_SEND_MODES = SCE_KERNEL_MSG_PIPE_MODE_FULL;
constexpr SceUInt32 MSG_PIPE_TRY_RECEIVE_MODES = SCE_KERNEL_MSG_PIPE_MODE_FULL | SCE_KERNEL_MSG_PIPE_MODE_DONT_REMOVE;

// Returns the error the list and the mode of a message pipe call get, or SCE_KERNEL_OK
static SceInt32 check_msg_pipe_args(Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 mode, SceUInt32 modes) {
    if (!vectors)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (count == 0)
        return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
    if (mode & ~modes)
        return SCE_KERNEL_ERROR_ILLEGAL_MODE;
    return SCE_KERNEL_OK;
}

// Reads the block of a message pipe syscall that may wait and checks the call, giving the pipe or the
// error. A DONT_WAIT call to an object that isn't a pipe is accepted and gives a null pipe.
static std::expected<MsgPipeRef, SceInt32> check_msg_pipe_wait(EmuEnvState &emuenv, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt, SceUInt32 modes, SceKernelMsgPipeVectorOpt &opt) {
    // The block is read whole before anything else, and a bad one runs no callbacks
    if (!copy_from_guest(emuenv.mem, &opt, pOpt.address(), sizeof(opt)))
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The UID must name an object of any class before the arguments are checked
    if (!emuenv.kernel.objects.find(msgPipeId))
        return std::unexpected(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    if (const SceInt32 error = check_msg_pipe_args(vectors, count, opt.mode, modes))
        return std::unexpected(error);
    MsgPipeRef msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe && !(opt.mode & SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT))
        return std::unexpected(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    return msgpipe;
}

// A DONT_WAIT message pipe call returns at once and goes to a queue of the process, which 8 kernel
// threads serve in order. Each makes the call as a waiting one, at the priority its caller had,
// without the size and result words, and the pipe's event shows how it ended. At most 255 calls
// are queued or running, and a call refused at that limit keeps one of them for good.
constexpr SceInt32 SCE_KERNEL_ERROR_MSG_PIPE_ASYNC_LIMIT = static_cast<SceInt32>(0x80028225);
constexpr SceUInt32 MSG_PIPE_ASYNC_SLOTS = 255;
constexpr int MSG_PIPE_ASYNC_WORKERS = 8;
// The list is copied for the call, which fails with NO_MEMORY for a list of 4 MiB and works for
// one of 2 MiB
constexpr SceUInt32 MSG_PIPE_ASYNC_MAX_LIST = 2 * 1024 * 1024;

struct MsgPipeAsyncCall {
    // Null for an object that isn't a pipe, which the call then leaves alone
    MsgPipeRef pipe;
    bool sending;
    SceUInt32 mode;
    // The kernel's copy of the list, which the worker frees
    Ptr<const MsgPipeVector> vectors;
    SceUInt32 count;
    Ptr<SceUInt32> timeout;
    int priority;
};

struct MsgPipeAsyncState {
    std::mutex mutex;
    std::deque<MsgPipeAsyncCall> queue;
    SceUInt32 in_use = 0;
    SceUInt32 lost = 0;
    int started_workers = 0;
    // Counts the queued calls, for the workers to wait on
    SemaphoreRef work = Ref<Semaphore>::make(0, "SceKernelMsgPipeAsync", 0, static_cast<SceInt32>(MSG_PIPE_ASYNC_SLOTS));
};

LIBRARY_INIT(SceThreadmgr) {
    emuenv.kernel.obj_store.create<MsgPipeAsyncState>();
}

static uint32_t msg_pipe_async_worker(EmuEnvState &emuenv, ThreadState &worker) {
    MsgPipeAsyncState &state = *emuenv.kernel.obj_store.get<MsgPipeAsyncState>();
    while (state.work->wait(worker, 1, nullptr, false) == SCE_KERNEL_OK) {
        MsgPipeAsyncCall call;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            call = std::move(state.queue.front());
            state.queue.pop_front();
        }
        worker.change_base_priority(call.priority);
        if (call.pipe) {
            if (call.sending)
                call.pipe->send(worker, call.mode, call.vectors, call.count, Ptr<SceSize>(), call.timeout, false);
            else
                call.pipe->receive(worker, call.mode, call.vectors, call.count, Ptr<SceSize>(), call.timeout, false);
        }
        deallocate(emuenv.mem, call.vectors.address());
        call.pipe = MsgPipeRef();
        const std::lock_guard<std::mutex> lock(state.mutex);
        --state.in_use;
    }
    return 0;
}

// Queues a DONT_WAIT call, after the checks it fails at once
static SceInt32 queue_msg_pipe_call(EmuEnvState &emuenv, ThreadState &thread, const MsgPipeRef &pipe, bool sending, SceUInt32 mode, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceUInt32> timeout) {
    if (count > std::numeric_limits<SceUInt32>::max() / sizeof(MsgPipeVector) || !is_valid_addr_len(emuenv.mem, vectors.address(), count * sizeof(MsgPipeVector)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    const SceUInt32 list_size = count * sizeof(MsgPipeVector);
    if (list_size > MSG_PIPE_ASYNC_MAX_LIST)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    MsgPipeAsyncState &state = *emuenv.kernel.obj_store.get<MsgPipeAsyncState>();
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        if (state.in_use >= MSG_PIPE_ASYNC_SLOTS - state.lost) {
            if (state.lost < MSG_PIPE_ASYNC_SLOTS)
                ++state.lost;
            return SCE_KERNEL_ERROR_MSG_PIPE_ASYNC_LIMIT;
        }
        // The workers start with the first call
        while (state.started_workers < MSG_PIPE_ASYNC_WORKERS) {
            const HostEntry entry = [&emuenv](ThreadState &worker) { return msg_pipe_async_worker(emuenv, worker); };
            // Kernel threads, which take none of the app's addresses or memory
            const auto worker = emuenv.kernel.create_thread(emuenv.mem, "SceKernelMsgPipeAsync", entry, SCE_KERNEL_DEFAULT_PRIORITY_USER, SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT, 0x1000, 0, true);
            if (!worker)
                return SCE_KERNEL_ERROR_NO_MEMORY;
            if ((*worker)->start(0, Ptr<void>()) < 0) {
                (*worker)->remove();
                return SCE_KERNEL_ERROR_NO_MEMORY;
            }
            ++state.started_workers;
        }
        // The call returns before the worker reads the list, which libkernel keeps on the caller's
        // stack, so the kernel takes its own copy
        const Address list = alloc(emuenv.mem, list_size, "SceKernelMsgPipeAsyncList");
        if (!list)
            return SCE_KERNEL_ERROR_NO_MEMORY;
        memcpy(Ptr<uint8_t>(list).get(emuenv.mem), vectors.cast<const uint8_t>().get(emuenv.mem), list_size);
        vectors = Ptr<const MsgPipeVector>(list);
        ++state.in_use;
        state.queue.push_back({ .pipe = pipe, .sending = sending, .mode = mode & ~SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT, .vectors = vectors, .count = count, .timeout = timeout, .priority = thread.get_priority() });
    }
    state.work->signal(1);
    return SCE_KERNEL_OK;
}

// Makes a message pipe call that may wait, or queues it with DONT_WAIT and runs the callbacks after
static SceInt32 msg_pipe_wait_call(EmuEnvState &emuenv, SceUID thread_id, const MsgPipeRef &pipe, bool sending, const SceKernelMsgPipeVectorOpt &opt, Ptr<const MsgPipeVector> vectors, SceUInt32 count, bool callbacks) {
    ThreadState &thread = *emuenv.kernel.get_thread(thread_id);
    if (opt.mode & SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT) {
        const SceInt32 result = queue_msg_pipe_call(emuenv, thread, pipe, sending, opt.mode, vectors, count, opt.timeout);
        if (callbacks)
            thread.process_callbacks();
        return result;
    }
    return sending ? pipe->send(thread, opt.mode, vectors, count, opt.result, opt.timeout, callbacks)
                   : pipe->receive(thread, opt.mode, vectors, count, opt.result, opt.timeout, callbacks);
}

// Reads the block of a message pipe try syscall and checks the call, giving the pipe or the error
static std::expected<MsgPipeRef, SceInt32> check_msg_pipe_try(EmuEnvState &emuenv, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt, SceUInt32 modes, SceKernelMsgPipeVectorOpt &opt) {
    if (!copy_from_guest(emuenv.mem, &opt, pOpt.address(), sizeof(opt)))
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    MsgPipeRef msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return std::unexpected(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    if (const SceInt32 error = check_msg_pipe_args(vectors, count, opt.mode, modes))
        return std::unexpected(error);
    return msgpipe;
}

EXPORT(SceInt32, _sceKernelReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelReceiveMsgPipeVector, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_wait(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_RECEIVE_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return msg_pipe_wait_call(emuenv, thread_id, *msgpipe, false, opt, vectors, count, false);
}

EXPORT(SceInt32, _sceKernelReceiveMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelReceiveMsgPipeVectorCB, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_wait(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_RECEIVE_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return msg_pipe_wait_call(emuenv, thread_id, *msgpipe, false, opt, vectors, count, true);
}

EXPORT(SceUID, _sceKernelRegisterThreadEventHandler, Ptr<const char> name, SceUID thread_mask, SceUInt32 mask, sceKernelRegisterThreadEventHandlerOpt *opt) {
    TRACY_FUNC(_sceKernelRegisterThreadEventHandler, name, thread_mask, mask, opt);
    if (!opt)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, 0, name_copy))
        return RET_ERROR(error);
    const SceUID target = thread_mask ? thread_mask : thread_id;
    if (target != SCE_KERNEL_THREAD_ID_PROCESS_ALL_ID && !emuenv.kernel.get_thread(target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.get_thread(thread_id)->in_event_handler())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    // A thread that registers for itself has started already, so it can only ask for its end
    const bool bad_mask = target == thread_id ? mask != SCE_KERNEL_THREAD_EVENT_TYPE_END : (mask & ~(SCE_KERNEL_THREAD_EVENT_TYPE_START | SCE_KERNEL_THREAD_EVENT_TYPE_END)) != 0;
    if (bad_mask)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!is_executable_range(*emuenv.kernel.obj_store.get<SysmemState>(), opt->handler.address(), sizeof(uint32_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return emuenv.kernel.register_thread_event_handler(Ref<ThreadEventHandler>::make(name_copy.data(), target, mask, opt->handler.address(), opt->common));
}

EXPORT(SceInt32, _sceKernelSendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelSendMsgPipeVector, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_wait(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_SEND_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return msg_pipe_wait_call(emuenv, thread_id, *msgpipe, true, opt, vectors, count, false);
}

EXPORT(SceInt32, _sceKernelSendMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelSendMsgPipeVectorCB, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_wait(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_SEND_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return msg_pipe_wait_call(emuenv, thread_id, *msgpipe, true, opt, vectors, count, true);
}

EXPORT(SceInt32, _sceKernelSetEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, const SceKernelEventNotifyOpt *opt) {
    TRACY_FUNC(_sceKernelSetEventWithNotifyCallback, event_id, set_pattern, opt);
    if (!opt)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const EventRef event = emuenv.kernel.objects.find<Event>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse_and_notify(set_pattern, opt->user_data, true, opt->notify_arg);
}

EXPORT(int, _sceKernelSetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(_sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    if (const int error = vm_block_copy_error(emuenv.mem, pCpuRegisterInfo))
        return RET_ERROR(error);
    if (const int error = vm_block_copy_error(emuenv.mem, pVfpRegisterInfo))
        return RET_ERROR(error);
    const SceKernelThreadCpuRegisterInfo *infoCpu = pCpuRegisterInfo.get(emuenv.mem);
    const SceKernelThreadVfpRegisterInfo *infoVfp = pVfpRegisterInfo.get(emuenv.mem);
    if (const int error = vm_uid_error(emuenv, thread_id, threadId))
        return RET_ERROR(error);
    if (!infoCpu && !infoVfp)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (const int error = vm_block_words_error(infoCpu, infoVfp))
        return RET_ERROR(error);
    ThreadStateRef thread;
    if (const int error = vm_thread(emuenv, threadId, thread))
        return RET_ERROR(error);
    if (const SceInt32 error = thread->set_vm_context(infoCpu, infoVfp))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelSetTimerEvent, SceUID timer_handle, SceInt32 type, Ptr<const SceKernelSysClock> interval, SceInt32 repeats) {
    TRACY_FUNC(_sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
    // The interval is read first, then the UID, the type and a missing interval are checked
    SceKernelSysClock value = 0;
    if (interval && !copy_from_guest(emuenv.mem, &value, interval.address(), sizeof(value)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    if (static_cast<SceUInt32>(type) > SCE_KERNEL_TIMER_TYPE_PULSE_EVENT)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_TYPE);
    if (!interval)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceInt32 result = timer->set_event(type == SCE_KERNEL_TIMER_TYPE_PULSE_EVENT, value, repeats);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceInt32, _sceKernelSetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(_sceKernelSetTimerTime, timer_handle, time);
    // The new time is read before the timer is looked up, and the old one goes back in its place
    SceKernelSysClock new_time = 0;
    if (!copy_from_guest(emuenv.mem, &new_time, time.address(), sizeof(new_time)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    const auto old_time = timer->set_time(new_time);
    if (!old_time)
        return RET_ERROR(old_time.error());
    const SceKernelSysClock old_value = *old_time;
    if (!copy_to_guest(emuenv.mem, time.address(), &old_value, sizeof(old_value)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, _sceKernelSignalLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelSignalLwCond, workarea);
    // The work area is copied in before anything is checked
    SceKernelLwCondWork work{};
    if (workarea && !copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const CondvarRef condvar = emuenv.kernel.objects.find<LwCond>(work.uid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    return condvar->signal_one();
}

EXPORT(int, _sceKernelSignalLwCondAll, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(_sceKernelSignalLwCondAll, workarea);
    // The work area is copied in before anything is checked
    SceKernelLwCondWork work{};
    if (workarea && !copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const CondvarRef condvar = emuenv.kernel.objects.find<LwCond>(work.uid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    return condvar->signal_all();
}

EXPORT(SceInt32, _sceKernelSignalLwCondTo, Ptr<SceKernelLwCondWork> workarea, SceUID thread_target) {
    TRACY_FUNC(_sceKernelSignalLwCondTo, workarea, thread_target);
    // The work area is copied in before anything is checked
    SceKernelLwCondWork work{};
    if (workarea && !copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceUID condid = work.uid;
    if (thread_target == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    // Both UIDs are looked up as any object first, and their classes are checked after the caller
    if (!emuenv.kernel.objects.find(condid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!emuenv.kernel.objects.find(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (thread_target == thread_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    if (!emuenv.kernel.get_thread(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const CondvarRef condvar = emuenv.kernel.objects.find<LwCond>(condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    // A thread that doesn't wait on the condition variable gives ILLEGAL_THREAD_ID
    return condvar->signal_to(thread_target);
}

EXPORT(int, _sceKernelStartThread, SceUID thid, SceSize arglen, Ptr<void> argp) {
    TRACY_FUNC(_sceKernelStartThread, thid, arglen, argp);
    if (thid == 0 || thid == thread_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    auto thread = emuenv.kernel.get_thread(thid);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.get_thread(thread_id)->in_event_handler())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    const int res = thread->start(arglen, argp);
    if (res < 0)
        return RET_ERROR(res);
    return res;
}

EXPORT(SceInt32, _sceKernelTryReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelTryReceiveMsgPipeVector, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_try(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_TRY_RECEIVE_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return (*msgpipe)->try_receive(*emuenv.kernel.get_thread(thread_id), opt.mode, vectors, count, opt.result);
}

EXPORT(SceInt32, _sceKernelTrySendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt) {
    TRACY_FUNC(_sceKernelTrySendMsgPipeVector, msgPipeId, vectors, count, pOpt);
    SceKernelMsgPipeVectorOpt opt;
    const auto msgpipe = check_msg_pipe_try(emuenv, msgPipeId, vectors, count, pOpt, MSG_PIPE_TRY_SEND_MODES, opt);
    if (!msgpipe)
        return RET_ERROR(msgpipe.error());
    return (*msgpipe)->try_send(*emuenv.kernel.get_thread(thread_id), opt.mode, vectors, count, opt.result);
}

EXPORT(SceInt32, _sceKernelUnlockLwMutex, Ptr<SceKernelLwMutexWork> workarea, SceInt32 unlock_count) {
    TRACY_FUNC(_sceKernelUnlockLwMutex, workarea, unlock_count);
    Ref<LwMutex> mutex;
    if (const SceInt32 error = find_lw_mutex(emuenv, workarea, mutex))
        return RET_ERROR(error);
    return mutex->unlock(*emuenv.kernel.get_thread(thread_id), unlock_count);
}

EXPORT(SceInt32, _sceKernelWaitCond, SceUID condId, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelWaitCond, condId, pTimeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const CondvarRef condvar = emuenv.kernel.objects.find<HeavyCond>(condId))
        result = condvar->wait(*emuenv.kernel.get_thread(thread_id), pTimeout ? &time_left : nullptr, false);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelWaitCondCB, SceUID condId, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelWaitCondCB, condId, pTimeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (const CondvarRef condvar = emuenv.kernel.objects.find<HeavyCond>(condId))
        result = condvar->wait(*emuenv.kernel.get_thread(thread_id), pTimeout ? &time_left : nullptr, true);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

// Copies in the block of a wait syscall, which is read as 0x10 bytes, and the timeout it points to
template <typename Block>
static bool copy_wait_block(const MemState &mem, Ptr<const Block> opt, Block &block, SceUInt32 &time_left) {
    if (!is_valid_addr_len(mem, opt.address(), 0x10) || !copy_from_guest(mem, &block, opt.address(), sizeof(block)))
        return false;
    return copy_timeout_in(mem, block.timeout, time_left);
}

// The wait works on copies of the outputs, which are written back in order after it, also when it
// fails, so callbacks that run during the wait still see the old values
static SceInt32 wait_event_syscall(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<const SceKernelWaitEventOpt> opt, bool callbacks) {
    SceKernelWaitEventOpt block;
    SceUInt32 timeout;
    if (!copy_wait_block(emuenv.mem, opt, block, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceUInt32 pattern = 0;
    SceUInt64 user_data = 0;
    SceInt32 result;
    if (const EventRef event = emuenv.kernel.objects.find<Event>(event_id))
        result = event->wait(*emuenv.kernel.get_thread(thread_id), bit_pattern, result_pattern ? &pattern : nullptr, block.user_data ? &user_data : nullptr, block.timeout ? &timeout : nullptr, callbacks);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if ((result_pattern && !copy_out(emuenv.mem, result_pattern, pattern)) || (block.user_data && !copy_out(emuenv.mem, block.user_data, user_data)) || !copy_timeout_out(emuenv.mem, block.timeout, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

static SceInt32 wait_event_flag_syscall(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID evf_id, SceUInt32 bit_pattern, SceUInt32 wait_mode, Ptr<const SceKernelWaitEventFlagOpt> opt, bool callbacks) {
    SceKernelWaitEventFlagOpt block;
    SceUInt32 timeout;
    if (!copy_wait_block(emuenv.mem, opt, block, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // Out bits the wait doesn't write read 0
    SceUInt32 pattern = 0;
    SceInt32 result;
    if (const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(evf_id))
        result = event->wait(*emuenv.kernel.get_thread(thread_id), bit_pattern, wait_mode, block.result_pattern ? &pattern : nullptr, block.timeout ? &timeout : nullptr, callbacks);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    if ((block.result_pattern && !copy_out(emuenv.mem, block.result_pattern, pattern)) || !copy_timeout_out(emuenv.mem, block.timeout, timeout))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelWaitEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<const SceKernelWaitEventOpt> opt) {
    TRACY_FUNC(_sceKernelWaitEvent, event_id, bit_pattern, result_pattern, opt);
    return wait_event_syscall(emuenv, export_name, thread_id, event_id, bit_pattern, result_pattern, opt, false);
}

EXPORT(SceInt32, _sceKernelWaitEventCB, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<const SceKernelWaitEventOpt> opt) {
    TRACY_FUNC(_sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, opt);
    return wait_event_syscall(emuenv, export_name, thread_id, event_id, bit_pattern, result_pattern, opt, true);
}

EXPORT(SceInt32, _sceKernelWaitEventFlag, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<const SceKernelWaitEventFlagOpt> opt) {
    TRACY_FUNC(_sceKernelWaitEventFlag, evfId, bitPattern, waitMode, opt);
    return wait_event_flag_syscall(emuenv, export_name, thread_id, evfId, bitPattern, waitMode, opt, false);
}

EXPORT(SceInt32, _sceKernelWaitEventFlagCB, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<const SceKernelWaitEventFlagOpt> opt) {
    TRACY_FUNC(_sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, opt);
    return wait_event_flag_syscall(emuenv, export_name, thread_id, evfId, bitPattern, waitMode, opt, true);
}

EXPORT(int, _sceKernelWaitException) {
    TRACY_FUNC(_sceKernelWaitException);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelWaitExceptionCB) {
    TRACY_FUNC(_sceKernelWaitExceptionCB);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelWaitLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitLwCond, workarea, timeout);
    // The work area, then the timeout, are copied in before anything is checked
    SceKernelLwCondWork work{};
    if (workarea && !copy_from_guest(emuenv.mem, &work, workarea.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (!workarea)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    else if (const CondvarRef condvar = emuenv.kernel.objects.find<LwCond>(work.uid))
        result = condvar->wait(*emuenv.kernel.get_thread(thread_id), timeout ? &time_left : nullptr, false);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelWaitLwCondCB, Ptr<SceKernelLwCondWork> pWork, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelWaitLwCondCB, pWork, pTimeout);
    // The work area, then the timeout, are copied in before anything is checked
    SceKernelLwCondWork work{};
    if (pWork && !copy_from_guest(emuenv.mem, &work, pWork.address(), sizeof(work)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 result;
    if (!pWork)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    else if (const CondvarRef condvar = emuenv.kernel.objects.find<LwCond>(work.uid))
        result = condvar->wait(*emuenv.kernel.get_thread(thread_id), pTimeout ? &time_left : nullptr, true);
    else
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

// Copies the block, checks the list, the count and the mode, copies the list and the timeout in,
// waits, then copies every result entry and the timeout out. Returns the error or the number of
// results.
static SceInt32 wait_multiple_events_syscall(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<const SceKernelWaitMultipleEventsOpt> opt, bool callbacks) {
    SceKernelWaitMultipleEventsOpt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!events)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (count > SCE_KERNEL_MULTIPLE_EVENTS_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    // Only bit 0 tells OR from AND
    if (mode & ~(SCE_KERNEL_EVENT_WAIT_MODE_OR | SCE_KERNEL_EVENT_WAIT_MODE_AND))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MODE);

    MultipleEventWait wait(*emuenv.kernel.get_thread(thread_id), mode & SCE_KERNEL_EVENT_WAIT_MODE_OR, count, static_cast<bool>(block.results));
    if (!copy_from_guest(emuenv.mem, wait.list.data(), events.address(), count * sizeof(SceKernelWaitEvent)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // A UID that names no object becomes UNKNOWN_EVENT_ID, so all of them report the first listed
    std::array<SceUID, SCE_KERNEL_MULTIPLE_EVENTS_MAX> listed_uids;
    std::array<Ref<KernelObject>, SCE_KERNEL_MULTIPLE_EVENTS_MAX> listed_objects;
    for (SceUInt32 i = 0; i < count; ++i) {
        listed_uids[i] = wait.list[i].eventId;
        listed_objects[i] = emuenv.kernel.objects.find(listed_uids[i]);
        if (!listed_objects[i])
            wait.list[i].eventId = SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID;
    }
    // The timeout is read once, before the wait
    SceUInt32 timeout = 0;
    if (block.timeout && !copy_from_guest(emuenv.mem, &timeout, block.timeout.address(), sizeof(timeout)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    SceInt32 result = wait.run(emuenv.kernel, block.timeout ? &timeout : nullptr, callbacks);
    if (result == SCE_KERNEL_ERROR_THREAD_STOPPED)
        return result;
    if (block.results) {
        // Each result reports the first listed UID of its entry's object
        for (SceUInt32 i = 0; i < wait.written; ++i) {
            SceUInt32 entry = 0;
            while (wait.list[entry].eventId != wait.result_array[i].eventId)
                ++entry;
            SceUInt32 first = 0;
            while (listed_objects[first] != listed_objects[entry])
                ++first;
            wait.result_array[i].eventId = listed_uids[first];
        }
        if (!copy_to_guest(emuenv.mem, block.results.address(), wait.result_array.data(), count * sizeof(SceKernelResultEvent)))
            result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    }
    if (block.timeout && !copy_to_guest(emuenv.mem, block.timeout.address(), &timeout, sizeof(timeout)))
        result = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return result < 0 ? result : static_cast<SceInt32>(wait.written);
}

EXPORT(SceInt32, _sceKernelWaitMultipleEvents, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<const SceKernelWaitMultipleEventsOpt> opt) {
    TRACY_FUNC(_sceKernelWaitMultipleEvents, events, count, mode, opt);
    return wait_multiple_events_syscall(emuenv, export_name, thread_id, events, count, mode, opt, false);
}

EXPORT(SceInt32, _sceKernelWaitMultipleEventsCB, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<const SceKernelWaitMultipleEventsOpt> opt) {
    TRACY_FUNC(_sceKernelWaitMultipleEventsCB, events, count, mode, opt);
    return wait_multiple_events_syscall(emuenv, export_name, thread_id, events, count, mode, opt, true);
}

EXPORT(SceInt32, _sceKernelWaitSema, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelWaitSema, semaId, needCount, pTimeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The count is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(semaId);
    const SemaphoreRef semaphore = ref_cast<Semaphore>(object);
    SceInt32 result;
    if (!object)
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    else if (needCount < 1)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_COUNT);
    else if (!semaphore)
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    else
        result = semaphore->wait(*emuenv.kernel.get_thread(thread_id), needCount, pTimeout ? &time_left : nullptr, false);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(SceInt32, _sceKernelWaitSemaCB, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(_sceKernelWaitSemaCB, semaId, needCount, pTimeout);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The count is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(semaId);
    const SemaphoreRef semaphore = ref_cast<Semaphore>(object);
    SceInt32 result;
    if (!object)
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    else if (needCount < 1)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_COUNT);
    else if (!semaphore)
        result = RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    else
        result = semaphore->wait(*emuenv.kernel.get_thread(thread_id), needCount, pTimeout ? &time_left : nullptr, true);
    if (!copy_timeout_out(emuenv.mem, pTimeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

// Waits for a signal to thread, on a copy of the timeout that goes back to the app after the wait
static int wait_signal(EmuEnvState &emuenv, const char *export_name, ThreadState &thread, Ptr<SceUInt32> timeout, bool callbacks) {
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceInt32 result = thread.wait_for_signal(timeout ? &time_left : nullptr, callbacks);
    if (!copy_timeout_out(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelWaitSignal, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitSignal, unknown, delay, timeout);
    return wait_signal(emuenv, export_name, *emuenv.kernel.get_thread(thread_id), timeout, false);
}

EXPORT(int, _sceKernelWaitSignalCB, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitSignalCB, unknown, delay, timeout);
    return wait_signal(emuenv, export_name, *emuenv.kernel.get_thread(thread_id), timeout, true);
}

// Waits for thid to end, on copies of the status and the timeout. The timeout is copied in after
// the check of a 0 id. An unknown thread ends the call before anything is copied back. The status is
// copied back when the wait worked, then the timeout, and with a timeout only its copy can fail
// the call.
static int wait_thread_end(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout, bool callbacks) {
    if (thid == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    SceUInt32 time_left;
    if (!copy_timeout_in(emuenv.mem, timeout, time_left))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const ThreadStateRef target = emuenv.kernel.get_thread(thid);
    if (!target)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceInt32 status = 0;
    SceInt32 result;
    if (thid == thread_id)
        result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    else
        result = target->wait_for_thread_end(*emuenv.kernel.get_thread(thread_id), stat ? &status : nullptr, timeout ? &time_left : nullptr, callbacks);
    bool copied = result < 0 || !stat || copy_out(emuenv.mem, stat, status);
    if (timeout)
        copied = copy_timeout_out(emuenv.mem, timeout, time_left);
    if (!copied)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _sceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitThreadEnd, thid, stat, timeout);
    return wait_thread_end(emuenv, export_name, thread_id, thid, stat, timeout, false);
}

EXPORT(int, _sceKernelWaitThreadEndCB, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(_sceKernelWaitThreadEndCB, thid, stat, timeout);
    return wait_thread_end(emuenv, export_name, thread_id, thid, stat, timeout, true);
}

EXPORT(SceInt32, sceKernelCancelCallback, SceUID callbackId) {
    TRACY_FUNC(sceKernelCancelCallback, callbackId);
    const CallbackRef cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStateRef owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    owner->cancel_callback(*cb);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelChangeActiveCpuMask, SceUInt32 mask) {
    TRACY_FUNC(sceKernelChangeActiveCpuMask, mask);
    // Only system threads may change the active cores, and every Vita3K thread is an app's
    return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
}

EXPORT(SceInt32, sceKernelChangeThreadCpuAffinityMask, SceUID thid, SceInt32 affinity_mask) {
    TRACY_FUNC(sceKernelChangeThreadCpuAffinityMask, thid, affinity_mask);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thid ? thid : thread_id);

    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (affinity_mask & ~SCE_KERNEL_CPU_MASK_USER_ALL)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CPU_AFFINITY_MASK);

    return thread->change_affinity_mask(affinity_mask);
}

EXPORT(SceInt32, sceKernelChangeThreadPriority2, SceUID thid, SceInt32 priority) {
    TRACY_FUNC(sceKernelChangeThreadPriority2, thid, priority);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thid ? thid : thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const int resolved = resolve_priority(priority, *emuenv.kernel.get_thread(thread_id));
    if (resolved < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    return thread->change_base_priority(resolved);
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
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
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
    return emuenv.kernel.get_thread(thread_id)->process_callbacks();
}

EXPORT(int, sceKernelCheckWaitableStatus) {
    TRACY_FUNC(sceKernelCheckWaitableStatus);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelClearEvent, SceUID event_id, SceUInt32 clear_pattern) {
    TRACY_FUNC(sceKernelClearEvent, event_id, clear_pattern);
    if (const EventRef event = emuenv.kernel.objects.find<Event>(event_id))
        return event->clear(clear_pattern);
    return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
}

EXPORT(SceInt32, sceKernelClearEventFlag, SceUID evfId, SceUInt32 bitPattern) {
    TRACY_FUNC(sceKernelClearEventFlag, evfId, bitPattern);
    const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(evfId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->clear(bitPattern);
}

// The delete and the close of a condition variable each take either kind of UID
static bool delete_cond(EmuEnvState &emuenv, SceUID uid, SceUID thread_id) {
    return emuenv.kernel.objects.remove<HeavyCond>(uid, thread_id) || emuenv.kernel.objects.close<HeavyCond>(uid, thread_id);
}

EXPORT(int, sceKernelCloseCond, SceUID condition_variable_id) {
    TRACY_FUNC(sceKernelCloseCond, condition_variable_id);
    // A close of a condition variable is its delete
    if (!delete_cond(emuenv, condition_variable_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseEventFlag, SceUID evfId) {
    TRACY_FUNC(sceKernelCloseEventFlag, evfId);
    if (!emuenv.kernel.objects.close<EventFlag>(evfId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelCloseMsgPipe, SceUID msgPipeId) {
    TRACY_FUNC(sceKernelCloseMsgPipe, msgPipeId);
    if (!emuenv.kernel.objects.close<MsgPipe>(msgPipeId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseMutex, SceUID mutexId) {
    TRACY_FUNC(sceKernelCloseMutex, mutexId);
    if (!emuenv.kernel.objects.close<Mutex>(mutexId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseMutex_089, SceUID mutexId) {
    TRACY_FUNC(sceKernelCloseMutex_089, mutexId);
    return CALL_EXPORT(sceKernelCloseMutex, mutexId);
}

EXPORT(int, sceKernelCloseRWLock, SceUID rwLockId) {
    TRACY_FUNC(sceKernelCloseRWLock, rwLockId);
    if (!emuenv.kernel.objects.close<RWLock>(rwLockId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseSema, SceUID semaId) {
    TRACY_FUNC(sceKernelCloseSema, semaId);
    if (!emuenv.kernel.objects.close<Semaphore>(semaId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelCloseSimpleEvent, SceUID event_id) {
    TRACY_FUNC(sceKernelCloseSimpleEvent, event_id);
    if (!emuenv.kernel.objects.close<SimpleEvent>(event_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SIMPLE_EVENT_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCloseTimer, SceUID timerId) {
    TRACY_FUNC(sceKernelCloseTimer, timerId);
    if (!emuenv.kernel.objects.close<Timer>(timerId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return SCE_KERNEL_OK;
}

EXPORT(SceUID, sceKernelCreateCallback, Ptr<const char> name, SceUInt32 attr, Ptr<SceKernelCallbackFunction> callbackFunc, Ptr<void> pCommon) {
    TRACY_FUNC(sceKernelCreateCallback, name, attr, callbackFunc, pCommon);
    // With the openable attribute, a name past the kept length is refused before the attribute
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, attr, name_copy))
        return RET_ERROR(error);
    if (attr)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    if (!is_executable_range(*emuenv.kernel.obj_store.get<SysmemState>(), callbackFunc.address(), sizeof(uint32_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return emuenv.kernel.get_thread(thread_id)->add_callback(Ref<Callback>::make(thread_id, name_copy.data(), callbackFunc, pCommon));
}

// The option attributes that ask for the fields after them
constexpr SceUInt32 THREAD_OPT_FIELDS = SCE_KERNEL_THREAD_OPT_KSTACK_MEMTYPE | SCE_KERNEL_THREAD_OPT_USTACK_MEMTYPE | SCE_KERNEL_THREAD_OPT_UTLS_MEMTYPE | SCE_KERNEL_THREAD_OPT_USTACK_MEMID | SCE_KERNEL_THREAD_OPT_DATA_0X18;

// Returns the error a game's thread option struct gets, or SCE_KERNEL_OK
static SceInt32 check_thread_options(const SceKernelThreadOptParam &opt) {
    // Any other attribute makes the create ignore the struct
    if (opt.attr & ~THREAD_OPT_FIELDS)
        return SCE_KERNEL_OK;
    // A game can't choose its kernel stack, nor a block of its own for its stack
    if (opt.attr & SCE_KERNEL_THREAD_OPT_KSTACK_MEMTYPE)
        return SCE_KERNEL_ERROR_ILLEGAL_ATTR;
    if ((opt.attr & SCE_KERNEL_THREAD_OPT_USTACK_MEMTYPE) && opt.uStackMemType != SCE_KERNEL_MEMBLOCK_TYPE_USER_RW)
        return SCE_KERNEL_ERROR_ILLEGAL_TYPE;
    if ((opt.attr & SCE_KERNEL_THREAD_OPT_UTLS_MEMTYPE) && opt.uTLSMemType != SCE_KERNEL_MEMBLOCK_TYPE_USER_RW)
        return SCE_KERNEL_ERROR_ILLEGAL_TYPE;
    if (opt.attr & SCE_KERNEL_THREAD_OPT_USTACK_MEMID)
        return SCE_KERNEL_ERROR_ILLEGAL_ATTR;
    if ((opt.attr & SCE_KERNEL_THREAD_OPT_DATA_0X18) && (opt.data_0x18 & ~SCE_KERNEL_THREAD_OPT_DATA_0X18_DEFAULT))
        return SCE_KERNEL_ERROR_ILLEGAL_TYPE;
    return SCE_KERNEL_OK;
}

// The attributes sceKernelCreateThread takes
constexpr SceUInt32 THREAD_CREATE_ATTRS = SCE_KERNEL_ATTR_TH_PRIO | SCE_KERNEL_THREAD_ATTR_NOUSE_VFP | SCE_KERNEL_THREAD_ATTR_VM | SCE_KERNEL_THREAD_ATTR_USER;

EXPORT(int, sceKernelCreateThreadForUser, Ptr<const char> name, SceKernelThreadEntry entry, int init_priority, Ptr<const SceKernelCreateThread_opt> args) {
    TRACY_FUNC(sceKernelCreateThreadForUser, name, entry, init_priority, args);
    // The block of arguments past the third is copied before any check, then the name is read
    SceKernelCreateThread_opt options;
    if (!copy_from_guest(emuenv.mem, &options, args.address(), sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // NULL is read like any address
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, 0, name_copy))
        return RET_ERROR(error);
    // The option's size word is copied in, then that many bytes, and fields past its size read as 0
    SceKernelThreadOptParam opt{};
    if (const Address option = options.option.address()) {
        if (!is_valid_addr_len(emuenv.mem, option, sizeof(opt.size)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        const SceSize size = options.option.get(emuenv.mem)->size;
        if (size > sizeof(opt))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
        if (!is_valid_addr_len(emuenv.mem, option, size))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        memcpy(&opt, options.option.get(emuenv.mem), size);
    }
    // The context and the affinity are checked before the entry, and the entry before the attributes,
    // the priority and the stack
    if (emuenv.kernel.get_thread(thread_id)->in_event_handler())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    if (options.cpu_affinity_mask & ~SCE_KERNEL_CPU_MASK_USER_ALL)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CPU_AFFINITY_MASK);
    if (!is_executable_range(*emuenv.kernel.obj_store.get<SysmemState>(), entry.address(), sizeof(uint32_t)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (init_priority != SCE_KERNEL_CURRENT_THREAD_PRIORITY && !is_user_priority(init_priority))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
    const SceSize stack_size = static_cast<SceSize>(options.stack_size);
    if (stack_size == 0 || stack_size > SCE_KERNEL_THREAD_STACK_SIZE_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);
    if (options.attr & ~THREAD_CREATE_ATTRS)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    if (const SceInt32 error = check_thread_options(opt))
        return RET_ERROR(error);
    // The new thread starts at the creating thread's current priority
    if (init_priority == SCE_KERNEL_CURRENT_THREAD_PRIORITY)
        init_priority = emuenv.kernel.get_thread(thread_id)->get_priority();

    const auto thread = emuenv.kernel.create_thread(emuenv.mem, name_copy.data(), entry.cast<void>(), init_priority, options.cpu_affinity_mask, options.stack_size, options.attr);
    if (!thread)
        return RET_ERROR(thread.error());
    return (*thread)->id;
}

static int delay_thread(KernelState &kernel, SceUID thread_id, SceUInt delay_us) {
    if (delay_us == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    // Shorter delays last 200 microseconds
    delay_us = std::max(delay_us, 200u);
    const ThreadStateRef thread = kernel.get_thread(thread_id);
    const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(delay_us);
    return thread->delay_until(deadline, false);
}

static int delay_thread_cb(KernelState &kernel, SceUID thread_id, SceUInt delay_us) {
    // Like the plain delay, and without running callbacks
    if (delay_us == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    delay_us = std::max(delay_us, 200u);
    // Time spent in callbacks counts toward the delay
    const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(delay_us);
    const ThreadStateRef thread = kernel.get_thread(thread_id);
    return thread->delay_until(deadline, true);
}

EXPORT(int, sceKernelDelayThread, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThread, delay);
    return delay_thread(emuenv.kernel, thread_id, delay);
}

EXPORT(int, sceKernelDelayThread200, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThread200, delay);
    if (delay < 201)
        delay = 201;
    return delay_thread(emuenv.kernel, thread_id, delay);
}

EXPORT(int, sceKernelDelayThreadCB, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThreadCB, delay);
    return delay_thread_cb(emuenv.kernel, thread_id, delay);
}

EXPORT(int, sceKernelDelayThreadCB200, SceUInt delay) {
    TRACY_FUNC(sceKernelDelayThreadCB200, delay);
    if (delay < 201)
        delay = 201;
    return delay_thread_cb(emuenv.kernel, thread_id, delay);
}

EXPORT(int, sceKernelDeleteCallback, SceUID callbackId) {
    TRACY_FUNC(sceKernelDeleteCallback, callbackId);
    const CallbackRef cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStateRef owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!owner->delete_callback(*cb))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    return 0;
}

EXPORT(int, sceKernelDeleteCond, SceUID condition_variable_id) {
    TRACY_FUNC(sceKernelDeleteCond, condition_variable_id);
    if (!delete_cond(emuenv, condition_variable_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteEventFlag, SceUID event_id) {
    TRACY_FUNC(sceKernelDeleteEventFlag, event_id);
    if (!emuenv.kernel.objects.remove<EventFlag>(event_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);

    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelDeleteMsgPipe, SceUID msgPipeId) {
    TRACY_FUNC(sceKernelDeleteMsgPipe, msgPipeId);
    if (!emuenv.kernel.objects.remove<MsgPipe>(msgPipeId, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteMutex, SceUID mutexid) {
    TRACY_FUNC(sceKernelDeleteMutex, mutexid);
    if (!emuenv.kernel.objects.remove<Mutex>(mutexid, thread_id))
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
    if (!emuenv.kernel.objects.remove<Semaphore>(semaid, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteSimpleEvent, SceUID event_id) {
    TRACY_FUNC(sceKernelDeleteSimpleEvent, event_id);
    if (!emuenv.kernel.objects.remove<SimpleEvent>(event_id, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SIMPLE_EVENT_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelDeleteThread, SceUID thid) {
    TRACY_FUNC(sceKernelDeleteThread, thid);
    if (thid == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thid);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.get_thread(thread_id)->in_event_handler())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    // A thread can't delete itself, it has to exit and delete
    if (thid == thread_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    if (const SceInt32 error = thread->remove_dormant())
        return RET_ERROR(error);
    return 0;
}

EXPORT(int, sceKernelDeleteTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelDeleteTimer, timer_handle);
    if (!emuenv.kernel.objects.remove<Timer>(timer_handle, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelExitDeleteThread, int status) {
    TRACY_FUNC(sceKernelExitDeleteThread, status);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    thread->exit_delete(status);

    return status;
}

EXPORT(SceInt32, sceKernelGetCallbackCount, SceUID callbackId) {
    TRACY_FUNC(sceKernelGetCallbackCount, callbackId);
    const CallbackRef cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStateRef owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return owner->callback_notifications(*cb).count;
}

EXPORT(SceUID, sceKernelGetMsgPipeCreatorId, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelGetMsgPipeCreatorId, pName);
    // An openable name has at most 31 characters, so a longer one finds nothing
    UidName name;
    const SceInt32 error = copy_uid_name(emuenv.mem, pName, SCE_KERNEL_ATTR_OPENABLE, name);
    if (error == SCE_KERNEL_ERROR_UID_NAME_TOO_LONG)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    if (error)
        return RET_ERROR(error);
    const Ref<KernelObject> object = emuenv.kernel.objects.find_openable(name.data());
    if (!object)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    if (!ref_cast<MsgPipe>(object))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    // Every pipe was created by the one process Vita3K runs
    return PROCESS_ID;
}

EXPORT(int, sceKernelGetProcessId) {
    TRACY_FUNC(sceKernelGetProcessId);
    STUBBED("pid: 1");
    return PROCESS_ID;
}

EXPORT(uint64_t, sceKernelGetSystemTimeWide) {
    TRACY_FUNC(sceKernelGetSystemTimeWide);
    return util::steady_time_us();
}

EXPORT(SceInt32, sceKernelGetThreadCpuAffinityMask, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadCpuAffinityMask, thid);
    return CALL_EXPORT(_sceKernelGetThreadCpuAffinityMask, thid);
}

EXPORT(int, sceKernelGetThreadStackFreeSize, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadStackFreeSize, thid);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thid ? thid : thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return thread->stack_free_size();
}

EXPORT(Ptr<void>, sceKernelGetThreadTLSAddr, SceUID thid, int key) {
    TRACY_FUNC(sceKernelGetThreadTLSAddr, thid, key);
    return emuenv.kernel.get_thread_tls_addr(emuenv.mem, thid, key);
}

EXPORT(SceInt32, sceKernelGetThreadmgrUIDClass, SceUID uid) {
    TRACY_FUNC(sceKernelGetThreadmgrUIDClass, uid);
    const Ref<KernelObject> obj = emuenv.kernel.objects.find(uid);
    if (!obj)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    // A class the thread manager doesn't report, like a memory block
    if (obj->get_uid_class() == UidClass::none)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    return std::to_underlying(obj->get_uid_class());
}

EXPORT(uint64_t, sceKernelGetTimerBaseWide, SceUID timer_handle) {
    TRACY_FUNC(sceKernelGetTimerBaseWide, timer_handle);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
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
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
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
    const CallbackRef cb = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!cb)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStateRef owner = emuenv.kernel.get_thread(cb->thread_id);
    if (!owner)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    owner->notify_callback(*cb, notifyArg, SCE_UID_INVALID_UID);

    return SCE_KERNEL_OK;
}

// Finds the openable object of any class with this guest name, or returns the error for the name
static SceInt32 find_by_name(EmuEnvState &emuenv, Ptr<const char> name, Ref<KernelObject> &object) {
    // A name is looked up as an openable one, so a long one is refused
    UidName name_copy;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, name, SCE_KERNEL_ATTR_OPENABLE, name_copy))
        return error;
    object = emuenv.kernel.objects.find_openable(name_copy.data());
    if (!object)
        return SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME;
    return SCE_KERNEL_OK;
}

// Opens the T with this name. The thread manager finds the name and checks the class itself
template <KernelObjectClass T>
static SceUID open_by_name(EmuEnvState &emuenv, const char *export_name, Ptr<const char> name) {
    Ref<KernelObject> object;
    if (const SceInt32 error = find_by_name(emuenv, name, object))
        return RET_ERROR(error);
    if (!object->is<T>())
        return RET_ERROR(SCE_KERNEL_ERROR_DIFFERENT_UID_CLASS);
    if (const SceUID uid = emuenv.kernel.objects.open(object, emuenv.kernel.get_next_uid()))
        return uid;
    // A delete of the last UID came first
    return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
}

// Opens the T with this name. Sysmem finds the name and checks the class in one call
template <KernelObjectClass T>
static SceUID sysmem_open_by_name(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> name) {
    Ref<KernelObject> object;
    if (const SceInt32 error = find_by_name(emuenv, name, object))
        return RET_ERROR(error);
    if (!object->is<T>())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    const SceUID uid = emuenv.kernel.objects.open(object, emuenv.kernel.get_next_uid());
    if (!uid)
        return RET_ERROR(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    // The open event tells its waiters, with the opening thread
    if (const Ref<Event> event = ref_cast<Event>(object))
        (void)event->set_system_event(SCE_KERNEL_EVENT_OPEN, system_event_user_data(thread_id));
    return uid;
}

EXPORT(SceUID, sceKernelOpenCond, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenCond, pName);
    return open_by_name<HeavyCond>(emuenv, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenEventFlag, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenEventFlag, pName);
    return open_by_name<EventFlag>(emuenv, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenMsgPipe, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenMsgPipe, pName);
    return sysmem_open_by_name<MsgPipe>(emuenv, thread_id, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenMutex, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenMutex, pName);
    return open_by_name<Mutex>(emuenv, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenMutex_089, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenMutex_089, pName);
    return CALL_EXPORT(sceKernelOpenMutex, pName);
}

EXPORT(SceUID, sceKernelOpenRWLock, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenRWLock, pName);
    return open_by_name<RWLock>(emuenv, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenSema, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenSema, pName);
    return open_by_name<Semaphore>(emuenv, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenSimpleEvent, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenSimpleEvent, pName);
    return sysmem_open_by_name<SimpleEvent>(emuenv, thread_id, export_name, pName);
}

EXPORT(SceUID, sceKernelOpenTimer, Ptr<const char> pName) {
    TRACY_FUNC(sceKernelOpenTimer, pName);
    return sysmem_open_by_name<Timer>(emuenv, thread_id, export_name, pName);
}

EXPORT(int, sceKernelPollSema, SceUID semaid, int32_t needCount) {
    TRACY_FUNC(sceKernelPollSema, semaid, needCount);
    // The count is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(semaid);
    if (!object)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    if (needCount < 1)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_COUNT);
    const SemaphoreRef semaphore = ref_cast<Semaphore>(object);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return semaphore->poll(*emuenv.kernel.get_thread(thread_id), needCount);
}

EXPORT(SceInt32, sceKernelPulseEvent, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data) {
    TRACY_FUNC(sceKernelPulseEvent, event_id, set_pattern, user_data);
    const EventRef event = emuenv.kernel.objects.find<Event>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse(set_pattern, user_data, false);
}

EXPORT(SceInt32, sceKernelRegisterCallbackToEvent, SceUID event_id, SceUID callback_id) {
    TRACY_FUNC(sceKernelRegisterCallbackToEvent, event_id, callback_id);
    const Ref<RegisterCallback> event = emuenv.kernel.objects.find<RegisterCallback>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    CallbackRef callback = emuenv.kernel.objects.find<Callback>(callback_id);
    if (!callback)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    // The callback gets the event's UID as its notify ID
    return event->register_callback(emuenv.kernel, std::move(callback), event_id);
}

EXPORT(int, sceKernelResumeThreadForVM, SceUID threadId) {
    TRACY_FUNC(sceKernelResumeThreadForVM, threadId);
    ThreadStateRef thread;
    if (const int error = vm_target(emuenv, thread_id, threadId, thread))
        return RET_ERROR(error);
    const int count = thread->vm_resume();
    return count < 0 ? RET_ERROR(count) : count;
}

EXPORT(int, sceKernelSendSignal, SceUID target_thread_id) {
    TRACY_FUNC(sceKernelSendSignal, target_thread_id);
    if (target_thread_id == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    const ThreadStateRef thread = emuenv.kernel.get_thread(target_thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return thread->send_signal();
}

EXPORT(SceInt32, sceKernelSetEvent, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data) {
    TRACY_FUNC(sceKernelSetEvent, event_id, set_pattern, user_data);
    const EventRef event = emuenv.kernel.objects.find<Event>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->set_or_pulse(set_pattern, user_data, true);
}

EXPORT(SceInt32, sceKernelSetEventFlag, SceUID evfId, SceUInt32 bitPattern) {
    TRACY_FUNC(sceKernelSetEventFlag, evfId, bitPattern);
    const EventFlagRef event = emuenv.kernel.objects.find<EventFlag>(evfId);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVF_ID);
    return event->set(bitPattern);
}

EXPORT(SceUInt64, sceKernelSetTimerTimeWide, SceUID timer_handle, SceUInt64 time) {
    TRACY_FUNC(sceKernelSetTimerTimeWide, timer_handle, time);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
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
    const CondvarRef condvar = emuenv.kernel.objects.find<HeavyCond>(condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return condvar->signal_one();
}

EXPORT(int, sceKernelSignalCondAll, SceUID condid) {
    TRACY_FUNC(sceKernelSignalCondAll, condid);
    const CondvarRef condvar = emuenv.kernel.objects.find<HeavyCond>(condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    return condvar->signal_all();
}

EXPORT(int, sceKernelSignalCondTo, SceUID condid, SceUID thread_target) {
    TRACY_FUNC(sceKernelSignalCondTo, condid, thread_target);
    if (thread_target == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    // Both UIDs are looked up as any object first, and their classes are checked after the caller
    if (!emuenv.kernel.objects.find(condid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    if (!emuenv.kernel.objects.find(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (thread_target == thread_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID);
    if (!emuenv.kernel.get_thread(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const CondvarRef condvar = emuenv.kernel.objects.find<HeavyCond>(condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_COND_ID);
    // A thread that doesn't wait on the condition variable gives ILLEGAL_THREAD_ID
    return condvar->signal_to(thread_target);
}

EXPORT(int, sceKernelSignalSema, SceUID semaid, int signal) {
    TRACY_FUNC(sceKernelSignalSema, semaid, signal);
    // The count is checked once the UID names an object, before its class is
    const Ref<KernelObject> object = emuenv.kernel.objects.find(semaid);
    if (!object)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    if (signal < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_COUNT);
    const SemaphoreRef semaphore = ref_cast<Semaphore>(object);
    if (!semaphore)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID);
    return semaphore->signal(signal);
}

EXPORT(int, sceKernelStartTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelStartTimer, timer_handle);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return timer->start();
}

EXPORT(int, sceKernelStopTimer, SceUID timer_handle) {
    TRACY_FUNC(sceKernelStopTimer, timer_handle);
    const TimerRef timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    if (!timer)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID);
    return timer->stop();
}

EXPORT(int, sceKernelSuspendThreadForVM, SceUID threadId) {
    TRACY_FUNC(sceKernelSuspendThreadForVM, threadId);
    ThreadStateRef thread;
    if (const int error = vm_target(emuenv, thread_id, threadId, thread))
        return RET_ERROR(error);
    const int count = thread->vm_suspend();
    return count < 0 ? RET_ERROR(count) : count;
}

EXPORT(int, sceKernelTryLockMutex, SceUID mutexid, int lock_count) {
    TRACY_FUNC(sceKernelTryLockMutex, mutexid, lock_count);
    const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexid);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return mutex->try_acquire(*emuenv.kernel.get_thread(thread_id), lock_count);
}

EXPORT(SceInt32, sceKernelTryLockReadRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelTryLockReadRWLock, lock_id);
    const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->try_acquire(*emuenv.kernel.get_thread(thread_id), false);
}

EXPORT(SceInt32, sceKernelTryLockWriteRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelTryLockWriteRWLock, lock_id);
    const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->try_acquire(*emuenv.kernel.get_thread(thread_id), true);
}

EXPORT(int, sceKernelUnlockMutex, SceUID mutexid, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockMutex, mutexid, unlock_count);
    const MutexRef mutex = emuenv.kernel.objects.find<Mutex>(mutexid);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MUTEX_ID);
    return mutex->release(*emuenv.kernel.get_thread(thread_id), unlock_count);
}

EXPORT(int, sceKernelUnlockReadRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelUnlockReadRWLock, lock_id);
    const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->release(*emuenv.kernel.get_thread(thread_id), false);
}

EXPORT(int, sceKernelUnlockWriteRWLock, SceUID lock_id) {
    TRACY_FUNC(sceKernelUnlockWriteRWLock, lock_id);
    const RWLockRef rwlock = emuenv.kernel.objects.find<RWLock>(lock_id);
    if (!rwlock)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_RW_LOCK_ID);
    return rwlock->release(*emuenv.kernel.get_thread(thread_id), true);
}

EXPORT(SceInt32, sceKernelUnregisterCallbackFromEvent, SceUID event_id, SceUID callback_id) {
    TRACY_FUNC(sceKernelUnregisterCallbackFromEvent, event_id, callback_id);
    // Both UIDs must name an object before the event's class is checked
    if (!emuenv.kernel.objects.find(event_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    if (!emuenv.kernel.objects.find(callback_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const Ref<RegisterCallback> event = emuenv.kernel.objects.find<RegisterCallback>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->unregister_callback(callback_id);
}

EXPORT(SceInt32, sceKernelUnregisterCallbackFromEventAll, SceUID event_id) {
    TRACY_FUNC(sceKernelUnregisterCallbackFromEventAll, event_id);
    const Ref<RegisterCallback> event = emuenv.kernel.objects.find<RegisterCallback>(event_id);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    return event->unregister_callbacks();
}

EXPORT(SceInt32, sceKernelUnregisterThreadEventHandler, SceUID uid) {
    TRACY_FUNC(sceKernelUnregisterThreadEventHandler, uid);
    if (!emuenv.kernel.objects.find(uid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_EVENT_ID);
    if (emuenv.kernel.get_thread(thread_id)->in_event_handler())
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
    // A handler deleted by its own return value keeps its UID, but no call finds it
    const auto handler = emuenv.kernel.objects.find<ThreadEventHandler>(uid);
    if (!handler || !emuenv.kernel.unregister_thread_event_handler(*handler) || !emuenv.kernel.objects.remove<ThreadEventHandler>(uid, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_EVENT_ID);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelWaitThreadEndCB_089, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEndCB_089, thid, stat, timeout);
    return CALL_EXPORT(_sceKernelWaitThreadEndCB, thid, stat, timeout);
}

EXPORT(int, sceKernelWaitThreadEnd_089, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEnd_089, thid, stat, timeout);
    return CALL_EXPORT(_sceKernelWaitThreadEnd, thid, stat, timeout);
}

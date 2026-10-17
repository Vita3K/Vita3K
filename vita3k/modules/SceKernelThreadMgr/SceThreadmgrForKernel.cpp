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

#include "../SceSysmem/SceSysrootForKernel.h"
#include "SceThreadmgr.h"
#include <kernel/kernel_object.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <module/module.h>

#include <cstring>
#include <string>
#include <utility>

struct GuestListNode {
    Address next;
    Address prev;
};

struct GuestExceptionObject {
    Address owner_pid;
    Address cls;
    Address uid_entry;
    Address cache_next;
    Address waiters_next;
    Address waiters_prev;
    SceUInt32 lock;
    SceUInt32 waiting;
    SceUInt32 attributes;
    SceUInt32 reserved;
    Address pending_next;
    Address pending_prev;
    SceUID owner;
    SceUInt32 reserved2;
};

static_assert(sizeof(GuestListNode) == 8);
static_assert(sizeof(GuestExceptionObject) == 0x38);

class ProcessmgrException final : public WithClass<ProcessmgrException, KernelObject> {
public:
    static constexpr UidClass uid_class = UidClass::none;

    ProcessmgrException(const char *name, Block memory)
        : WithClass(name)
        , guest_memory(std::move(memory)) {}

    Block guest_memory;
};

constexpr Address process_timers_offset = 0x30;
constexpr Address process_timer_lock_offset = 0x38;
constexpr Address process_threads_offset = 0x2D0;
constexpr Address process_thread_count_offset = 0x2D8;
constexpr Address process_thread_peak_offset = 0x2DC;
constexpr Address process_unlimited_thread_count_offset = 0x2E0;
constexpr Address process_unlimited_thread_peak_offset = 0x2E4;
constexpr Address process_msg_pipes_offset = 0x2E8;
constexpr Address process_msg_pipe_lock_offset = 0x2F0;
constexpr Address process_worker_thread_offset = 0x330;
constexpr Address process_abort_event_flag_offset = 0x334;
constexpr Address process_abort_thread_offset = 0x338;
constexpr Address process_abort_code_offset = 0x33C;
constexpr Address process_lw_mutex_cache_lock_offset = 0x340;
constexpr Address process_lw_mutex_cache_offset = 0x344;
constexpr Address process_lw_mutex_cache_count_offset = 0x348;
constexpr Address process_abort_requested_offset = 0x34C;
constexpr Address process_exception_id_offset = 0x350;
constexpr Address process_exception_offset = 0x354;
constexpr Address process_lock_sema_offset = 0x14;
constexpr Address process_event_flag_offset = 0x18;
constexpr Address process_object_size = 0x358;

template <typename T>
bool write_process_field(MemState &mem, Ptr<void> process, Address offset, T value) {
    const Address address = process.address() + offset;
    auto *field = Ptr<T>(address).get(mem);
    if (!field || !is_valid_addr_len(mem, address, sizeof(T)))
        return false;
    *field = value;
    return true;
}

bool initialize_list_head(MemState &mem, Address address) {
    if (!is_valid_addr_len(mem, address, sizeof(GuestListNode)))
        return false;
    auto *head = Ptr<GuestListNode>(address).get(mem);
    if (!head)
        return false;
    head->next = address;
    head->prev = address;
    return true;
}

std::uint32_t process_worker(EmuEnvState &emuenv, ThreadState &thread, EventFlagRef abort_event, SceUID pid) {
    constexpr SceUInt32 worker_event_suspend = 0x00000001;
    constexpr SceUInt32 worker_event_exit = 0x80000000;
    constexpr SceUInt32 process_debug_suspend_exception = 0x11;
    for (;;) {
        SceUInt32 pattern = 0;
        const SceInt32 result = abort_event->wait(thread, worker_event_exit | worker_event_suspend, 3, &pattern, nullptr, false);
        if (result == SCE_KERNEL_ERROR_THREAD_STOPPED)
            return 0;
        if (result < 0) {
            LOG_ERROR("ThreadMgr worker for PID {} failed waiting on its abort flag: {}", pid, log_hex(result));
            return static_cast<SceUInt32>(result);
        }
        if (pattern & worker_event_exit)
            return 0;
        if (pattern & worker_event_suspend) {
            const SceUID thread_id = thread.id;
            LOG_INFO("ThreadMgr worker dispatching debug-suspend for PID {} (reason {})", pid, process_debug_suspend_exception);
            const SceInt32 suspend_result = CALL_EXPORT(SceSysrootForKernel_1247A825, pid, process_debug_suspend_exception);
            LOG_INFO("ThreadMgr worker debug-suspend for PID {} returned {}", pid, log_hex(suspend_result));
            if (suspend_result < 0)
                LOG_ERROR("ThreadMgr worker failed to suspend PID {}: {}", pid, log_hex(suspend_result));
        }
    }
}

EXPORT(int, ksceKernelGetFaultingProcess) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceThreadmgrForKernel_59D1D5B0, Ptr<void> process_class) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.set_threadmgr_process_class(caller->cpu->mem, process_class))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return SCE_KERNEL_OK;
}

EXPORT(Ptr<void>, SceThreadmgrForKernel_565BD2DA) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};
    const Ptr<void> thread_class = emuenv.kernel.get_threadmgr_thread_class(caller->cpu->mem);
    if (!thread_class)
        LOG_ERROR("Failed to create a guest ThreadMgr thread-class descriptor");
    return thread_class;
}

EXPORT(int, sceKernelThreadMgrProcessCreate, Ptr<void> process) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceKernelThreadMgrProcessCreate called from unknown thread {}", thread_id);
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, process.address(), process_object_size))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    const auto process_pid = Ptr<SceUID>(process.address() + 0x64).get(mem);
    if (!process_pid)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    if (!initialize_list_head(mem, process.address() + process_timers_offset)
        || !initialize_list_head(mem, process.address() + process_threads_offset)
        || !initialize_list_head(mem, process.address() + process_msg_pipes_offset)
        || !write_process_field(mem, process, process_timer_lock_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_thread_count_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_thread_peak_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_unlimited_thread_count_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_unlimited_thread_peak_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_lw_mutex_cache_lock_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_lw_mutex_cache_offset, Address{ 0 })
        || !write_process_field(mem, process, process_lw_mutex_cache_count_offset, SceInt32{ 0 })
        || !write_process_field(mem, process, process_worker_thread_offset, SceUID{ -1 })
        || !write_process_field(mem, process, process_abort_event_flag_offset, SceUID{ -1 })
        || !write_process_field(mem, process, process_abort_thread_offset, SceUID{ -1 })
        || !write_process_field(mem, process, process_abort_code_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_abort_requested_offset, SceUInt32{ 0 })
        || !write_process_field(mem, process, process_exception_id_offset, SceUID{ -1 })
        || !write_process_field(mem, process, process_exception_offset, Address{ 0 })) {
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    if (!emuenv.kernel.set_threadmgr_process_object(mem, process))
        return SCE_KERNEL_ERROR_NO_MEMORY;

    auto *process_lock = Ptr<SceUID>(process.address() + process_lock_sema_offset).get(mem);
    auto *process_event_flag = Ptr<SceUID>(process.address() + process_event_flag_offset).get(mem);
    if (!process_lock || !process_event_flag)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    if (*process_lock <= 0) {
        constexpr SceUInt attr = 0x8000;
        constexpr SceInt32 initial_count = 1;
        constexpr SceInt32 max_count = 1;
        constexpr char name[] = "SceKernelProcessmgrProcLock";
        if (const SceInt32 error = Semaphore::check_create(attr & ~0x8000u, initial_count, max_count, nullptr))
            return error;

        MemState *const address_space = emuenv.kernel.is_primary_address_space(mem) ? nullptr : &mem;
        const auto semaphore = Ref<Semaphore>::make(attr, name, initial_count, max_count, address_space, thread_id);
        *process_lock = emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
        if (*process_lock <= 0)
            return SCE_KERNEL_ERROR_NO_MEMORY;
        if (!emuenv.kernel.register_threadmgr_process_resource(mem, *process_lock)) {
            emuenv.kernel.objects.remove<Semaphore>(*process_lock, thread_id);
            *process_lock = -1;
            return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
        }
    }

    if (*process_event_flag <= 0) {
        constexpr SceUInt attr = 0x9000;
        constexpr SceUInt32 initial_pattern = 0x10000;
        constexpr char name[] = "SceKernelProcessmgrProc";
        if (const SceInt32 error = EventFlag::check_create(attr & ~0x8000u, nullptr))
            return error;

        const EventFlagRef event_flag = Ref<EventFlag>::make(attr, name, initial_pattern);
        *process_event_flag = emuenv.kernel.objects.add(event_flag, emuenv.kernel.get_next_uid());
        if (*process_event_flag <= 0)
            return SCE_KERNEL_ERROR_NO_MEMORY;
        if (!emuenv.kernel.register_threadmgr_process_resource(mem, *process_event_flag)) {
            emuenv.kernel.objects.remove<EventFlag>(*process_event_flag, thread_id);
            *process_event_flag = -1;
            return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
        }
    }

    auto *event_sema = Ptr<SceUID>(process.address() + 0x1C).get(mem);
    if (!event_sema)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (*event_sema == -1) {
        constexpr SceUInt attr = 0x8000;
        constexpr SceInt32 initial_count = 4;
        constexpr SceInt32 max_count = 4;
        constexpr char name[] = "SceKernelProcessmgrEventLock";
        if (const SceInt32 error = Semaphore::check_create(attr & ~0x8000u, initial_count, max_count, nullptr))
            return error;

        MemState *const address_space = emuenv.kernel.is_primary_address_space(mem) ? nullptr : &mem;
        const auto semaphore = Ref<Semaphore>::make(attr, name, initial_count, max_count, address_space, thread_id);
        *event_sema = emuenv.kernel.objects.add(semaphore, emuenv.kernel.get_next_uid());
        if (!emuenv.kernel.register_threadmgr_process_resource(mem, *event_sema)) {
            emuenv.kernel.objects.erase(*event_sema);
            *event_sema = -1;
            return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
        }
    }

    Block mutex_name = alloc_block(mem, sizeof("SceKernelMsgPipeListLock"), "ThreadMgr fast-mutex name");
    auto *mutex_name_data = mutex_name.get_ptr<char>().get(mem);
    if (!mutex_name_data)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    std::memcpy(mutex_name_data, "SceKernelMsgPipeListLock", sizeof("SceKernelMsgPipeListLock"));
    const SceInt32 mutex_result = CALL_EXPORT(ksceKernelInitializeFastMutex,
        Ptr<void>(process.address() + process_msg_pipe_lock_offset), mutex_name.get_ptr<const char>(), SceUInt32{ 0 }, Ptr<void>{});
    if (mutex_result < 0)
        return mutex_result;
    const SceUID msg_pipe_lock_uid = *Ptr<SceUID>(process.address() + process_msg_pipe_lock_offset + 8).get(mem);
    if (!emuenv.kernel.register_threadmgr_process_resource(mem, msg_pipe_lock_uid))
        return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;

    const std::string worker_name = "tworker: " + std::to_string(*process_pid);
    if (const SceInt32 error = EventFlag::check_create(0, nullptr))
        return error;
    const EventFlagRef abort_event = Ref<EventFlag>::make(0, worker_name.c_str(), 0);
    const SceUID abort_event_uid = emuenv.kernel.objects.add(abort_event, emuenv.kernel.get_next_uid());
    if (!emuenv.kernel.register_threadmgr_process_resource(mem, abort_event_uid)) {
        emuenv.kernel.objects.remove<EventFlag>(abort_event_uid, thread_id);
        return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    }
    if (!write_process_field(mem, process, process_abort_event_flag_offset, abort_event_uid))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    auto worker_result = emuenv.kernel.create_thread(mem, worker_name.c_str(),
        HostEntry([abort_event, pid = *process_pid, &emuenv](ThreadState &thread) { return process_worker(emuenv, thread, abort_event, pid); }),
        0xFE, 0xF, 0x1000, 0);
    if (!worker_result) {
        emuenv.kernel.objects.remove<EventFlag>(abort_event_uid, thread_id);
        write_process_field(mem, process, process_abort_event_flag_offset, SceUID{ -1 });
        return worker_result.error();
    }
    ThreadStateRef worker = std::move(*worker_result);
    if (!write_process_field(mem, process, process_worker_thread_offset, worker->id)) {
        worker->remove_dormant();
        emuenv.kernel.objects.remove<EventFlag>(abort_event_uid, thread_id);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    if (const SceInt32 start_result = worker->start(0, {}); start_result < 0) {
        worker->remove_dormant();
        emuenv.kernel.objects.remove<EventFlag>(abort_event_uid, thread_id);
        write_process_field(mem, process, process_worker_thread_offset, SceUID{ -1 });
        write_process_field(mem, process, process_abort_event_flag_offset, SceUID{ -1 });
        return start_result;
    }

    const auto cleanup_worker = [&] {
        abort_event->set(0x80000000);
        worker->remove();
        emuenv.kernel.objects.remove<EventFlag>(abort_event_uid, thread_id);
        write_process_field(mem, process, process_worker_thread_offset, SceUID{ -1 });
        write_process_field(mem, process, process_abort_event_flag_offset, SceUID{ -1 });
    };

    const Ptr<void> exception_class = emuenv.kernel.get_threadmgr_exception_class(mem);
    if (!exception_class) {
        cleanup_worker();
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    Block exception_memory = alloc_block(mem, sizeof(GuestExceptionObject), "ThreadMgr process exception object");
    auto *exception = exception_memory.get_ptr<GuestExceptionObject>().get(mem);
    if (!exception) {
        cleanup_worker();
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    const Address exception_address = exception_memory.get();
    *exception = GuestExceptionObject{
        .owner_pid = static_cast<Address>(*process_pid),
        .cls = exception_class.address(),
        // The guest GUID entry is not yet backed by Vita3K's UID/GUID implementation.
        .uid_entry = 0,
        .cache_next = exception_address + 8,
        .waiters_next = exception_address + 0x10,
        .waiters_prev = exception_address + 0x10,
        .lock = 1,
        .waiting = 0,
        .attributes = 0,
        .reserved = 0,
        .pending_next = exception_address + 0x28,
        .pending_prev = exception_address + 0x28,
        .owner = 0,
        .reserved2 = 0,
    };
    const SceUID exception_uid = emuenv.kernel.get_next_uid();
    const std::string exception_name = "excp: " + std::to_string(*process_pid);
    const auto exception_object = Ref<ProcessmgrException>::make(exception_name.c_str(), std::move(exception_memory));
    emuenv.kernel.objects.add(exception_object, exception_uid);
    if (!emuenv.kernel.register_threadmgr_process_resource(mem, exception_uid)) {
        emuenv.kernel.objects.erase(exception_uid);
        cleanup_worker();
        return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    }
    if (!write_process_field(mem, process, process_exception_id_offset, exception_uid)
        || !write_process_field(mem, process, process_exception_offset, exception_address)) {
        emuenv.kernel.objects.erase(exception_uid);
        write_process_field(mem, process, process_exception_id_offset, SceUID{ -1 });
        write_process_field(mem, process, process_exception_offset, Address{ 0 });
        cleanup_worker();
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    LOG_WARN_ONCE("ThreadMgr process exception objects have no GUID-entry backing; GUID lookups remain unsupported");

    return SCE_KERNEL_OK;
}

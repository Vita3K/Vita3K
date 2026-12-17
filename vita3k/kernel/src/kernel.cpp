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

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#endif

#include <cpu/arm.h>
#include <cpu/common.h>
#include <kernel/state.h>
#include <mem/functions.h>

#include <kernel/thread/thread_state.h>

#include <cpu/state.h>
#include <mem/ptr.h>
#include <util/log.h>

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>

#include <algorithm>
#include <limits>
#include <utility>

SceInt32 copy_uid_name(const MemState &mem, Ptr<const char> name, SceUInt32 attr, UidName &out) {
    if (!name)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    // Only the first 32 bytes are read, so a name that fills them may end at a page the app can't read
    const int length = strncpy_from_guest(mem, out.data(), name.address(), out.size());
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (length < static_cast<int>(out.size()))
        return SCE_KERNEL_OK;
    out.back() = '\0';
    return (attr & SCE_KERNEL_ATTR_OPENABLE) ? SCE_KERNEL_ERROR_UID_NAME_TOO_LONG : SCE_KERNEL_OK;
}

int CorenumAllocator::new_corenum() {
    const std::lock_guard<std::mutex> guard(lock);

    uint32_t size = 1;
    return alloc.allocate_from(0, size);
}

void CorenumAllocator::free_corenum(const int num) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.free(num, 1);
}

void CorenumAllocator::set_max_core_count(const std::size_t max) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.set_maximum(max);
}

// TODO implement cross platform debug thread name setter and eliminate SDL thread
struct ThreadParams {
    KernelState *kernel = nullptr;
    // Passed in rather than looked up, since the guest may delete the thread before it starts
    ThreadStateRef thread;
    SDL_Semaphore *host_may_destroy_params = nullptr;
};

static int SDLCALL thread_function(void *data) {
    assert(data != nullptr);
    ThreadParams params = *static_cast<const ThreadParams *>(data);
    SDL_SignalSemaphore(params.host_may_destroy_params);
    ThreadStateRef thread = std::move(params.thread);
#ifdef TRACY_ENABLE
    if (thread->name[0] != '\0') {
        tracy::SetThreadName(thread->name);
    } else {
        std::string th_name = "TID:" + std::to_string(thread->id);
        tracy::SetThreadName(th_name.c_str());
    }
#endif

    thread->run_loop();
    const uint32_t r0 = thread->cpu->get_reg(0);
    const SceUID id = thread->id;
    const int processor_id = thread->cpu->processor_id;
    // release our reference first so the erase below destroys the ThreadState before process_exit() is woken
    thread = nullptr;

    {
        std::lock_guard<std::mutex> lock(params.kernel->mutex);
        params.kernel->threads.erase(id);
        params.kernel->corenum_allocator.free_corenum(processor_id);
        params.kernel->thread_deleted_cond.notify_all();
    }

    return r0;
}

KernelState::KernelState()
    : debugger(*this) {
}

bool KernelState::init(MemState &mem, const CallImportFunc &call_import, bool cpu_opt) {
    self_auth_info.reset();
    // A new process registers its own libkernel addresses
    libkernel_addresses = {};
    timers.start();
    corenum_allocator.set_max_core_count(MAX_CORE_COUNT);
    start_tick = rtc_get_ticks(rtc_base_ticks());
    base_tick = { rtc_base_ticks() };
    this->call_import = call_import;
    this->cpu_opt = cpu_opt;
    mono_loader_mutex = MutexRef::make(SCE_KERNEL_MUTEX_ATTR_RECURSIVE, "VitaMonoLoaderLock", 0, nullptr, SCE_KERNEL_LOWEST_PRIORITY_KERNEL);
    kernel_objects.add(mono_loader_mutex, get_next_uid());

    // Generate halt instruction (NOP + WFI)
    halt_instruction = alloc(mem, 4, "halt_instruction");
    if (!halt_instruction)
        return false;
    const auto halt_ptr = Ptr<uint16_t>(halt_instruction).get(mem);
    halt_ptr[0] = arm::THUMB_NOP;
    halt_ptr[1] = arm::THUMB_WFI;

    return true;
}

void KernelState::load_process_param(MemState &mem, Ptr<uint32_t> ptr) {
    const SceProcessParam *param = ptr.cast<SceProcessParam>().get(mem);
    if (param->version == 0) {
        // Homebrews built with old vitasdk
        process_param = nullptr;
        return;
    }
    process_param = ptr.cast<SceProcessParam>();
    objects.any_uid_kind = param->fw_version < 0x03100000;
    // VAR_NID(__sce_libcparam, 0xDF084DFA)
    // no memory leak because we don't allocate memory for this variable intially
    export_nids[0xDF084DFA] = process_param.get(mem)->sce_libc_param.address();
}

void KernelState::set_memory_watch(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &thread : threads) {
        auto &cpu = *thread.second->cpu;
        if (enabled != cpu.get_log_mem()) {
            if (enabled)
                cpu.set_log_mem(true);
            else
                cpu.set_log_mem(false);
        }
    }
}

void KernelState::invalidate_jit_cache(Address start, size_t length) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[_, thread] : threads) {
        thread->cpu->invalidate_jit_cache(start, length);
    }
}

void KernelState::random_numbers(std::span<uint64_t> out) {
    const std::lock_guard<std::mutex> lock(random_mutex);
    // By reference, so the shared generator advances
    std::ranges::generate(out, std::ref(random_generator));
}

uint64_t KernelState::process_time_at(uint64_t clock_time) const {
    // The process started at the host clock time start_tick - base_tick.tick
    return clock_time - (start_tick - base_tick.tick);
}

ThreadStateRef KernelState::get_thread(SceUID thread_id) {
    // A deleted thread stays in threads until its host thread ends, but it left the object table
    return objects.find<ThreadState>(thread_id);
}

std::expected<ThreadStateRef, SceInt32> KernelState::create_thread(MemState &mem, std::string_view name, ThreadEntry entry, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr) {
    const SceUID id = get_next_uid();
    const int new_core_num = corenum_allocator.new_corenum();
    if (new_core_num < 0)
        LOG_ERROR("Out of core number to allocate, use 0");
    const int core_num = std::max(new_core_num, 0);
    CPUStatePtr cpu = init_cpu(cpu_opt, id, static_cast<std::size_t>(core_num), mem);
    if (!cpu) {
        if (new_core_num >= 0)
            corenum_allocator.free_corenum(new_core_num);
        return std::unexpected(SCE_KERNEL_ERROR_ERROR);
    }
    // A guest function the kernel calls returns to the halt instruction, in Thumb mode
    cpu->return_pc = halt_instruction | arm::THUMB_BIT;
    cpu->set_log_code(debugger.watch_code);
    cpu->set_log_mem(debugger.watch_memory);
    const ThreadStateRef thread = Ref<ThreadState>::make(id, *this, mem, std::move(cpu), name, std::move(entry), init_priority, affinity_mask, stack_size, attr);
    if (const SceInt32 error = thread->make_memory()) {
        if (new_core_num >= 0)
            corenum_allocator.free_corenum(new_core_num);
        return std::unexpected(error);
    }

    {
        const std::lock_guard<std::mutex> lock(mutex);
        threads.emplace(thread->id, thread);
        objects.add(thread, thread->id);
        // A new thread starts with the debugger's hold every thread has, and sees the pause too
        thread->set_suspended(threads_suspended);
        if (process_exiting)
            thread->remove();
    }

    ThreadParams params;
    params.kernel = this;
    params.thread = thread;

    params.host_may_destroy_params = SDL_CreateSemaphore(0);
    SDL_DetachThread(SDL_CreateThread(&thread_function, thread->name, &params));
    SDL_WaitSemaphore(params.host_may_destroy_params);
    SDL_DestroySemaphore(params.host_may_destroy_params);

    return thread;
}

Ptr<Ptr<void>> KernelState::get_thread_tls_addr(MemState &mem, SceUID thread_id, int key) {
    if (key < 0 || key >= SCE_KERNEL_TLS_KEY_COUNT)
        return Ptr<Ptr<void>>();
    const ThreadStateRef thread = get_thread(thread_id);
    if (!thread)
        return Ptr<Ptr<void>>();
    return thread->tls_key_addr(key);
}

void KernelState::remove_threads() {
    // In UID order, finding the next thread with mutex held. A thread created meanwhile sees
    // process_exiting and deletes itself.
    SceUID last = std::numeric_limits<SceUID>::min();
    while (true) {
        ThreadStateRef thread;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = threads.upper_bound(last);
            if (it == threads.end())
                return;
            last = it->first;
            thread = it->second;
        }
        thread->remove();
    }
}

void KernelState::request_process_exit(int res, std::optional<AppLaunchRequest> relaunch) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (std::exchange(process_exiting, true))
            return;
    }
    remove_threads();
    if (process_exit_callback)
        process_exit_callback(res, std::move(relaunch));
}

void KernelState::process_exit() {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        process_exiting = true;
    }
    remove_threads();

    std::unique_lock<std::mutex> lock(mutex);
    thread_deleted_cond.wait(lock, [this] { return threads.empty(); });
}

SceUID KernelState::register_thread_event_handler(ThreadEventHandlerRef handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    thread_event_handlers.push_back(*handler);
    return objects.add(std::move(handler), get_next_uid());
}

bool KernelState::unregister_thread_event_handler(ThreadEventHandler &handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    if (!handler.kernel_link.linked())
        return false;
    handler.deleted = true;
    if (handler.runs == 0)
        thread_event_handlers.remove(handler);
    return true;
}

void KernelState::set_threads_paused(bool paused) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (threads_paused == paused)
        return;
    // Set before the threads see it, so a thread that checks its holds meanwhile already sees it
    threads_paused = paused;
    for (auto &[_, thread] : threads)
        thread->pause_changed();
}

void KernelState::set_threads_suspended(bool suspended) {
    const std::lock_guard<std::mutex> lock(mutex);
    threads_suspended = suspended;
    for (auto &[_, thread] : threads)
        thread->set_suspended(suspended);
}

void KernelState::deinit(MemState &mem) {
    process_exit();
    timers.stop();
    threads.clear();

    {
        const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
        while (!thread_event_handlers.empty())
            thread_event_handlers.remove(thread_event_handlers.front());
    }
    objects.clear();
    if (mono_loader_mutex)
        kernel_objects.remove<Mutex>(std::exchange(mono_loader_mutex, nullptr)->uid, 0);

    loaded_modules.clear();
    sysmodules.records = {};
    sysmodules.ids = {};
    sysmodules.internal_ids = {};

    {
        std::lock_guard<std::mutex> lock(export_nids_mutex);
        export_nids.clear();
        export_nids_by_lib.clear();
        export_nid_owners.clear();
        var_stubs.clear();
        libraries = nullptr;
        func_binding_infos.clear();
        var_binding_infos.clear();
        module_uid_by_nid.clear();
    }

    corenum_allocator.alloc.reset();
    corenum_allocator.alloc.set_maximum(0);

    obj_store.clear();

    tls_address = Ptr<const void>(0);
    tls_psize = 0;
    tls_msize = 0;

    codec_blocks.clear();

    if (halt_instruction)
        deallocate(mem, std::exchange(halt_instruction, 0));

    process_param = nullptr;
    objects.any_uid_kind = false;
    client_vtable = Ptr<void>(0);
    shellsvc_client = Ptr<Address>(0);
    libc_dso_handle_main = Ptr<void>(0);

    debugger.deinit();

    next_uid = 1;

    threads_paused = false;
    process_exiting = false;
}

void KernelModule::set_state(ModuleState new_state) {
    state = new_state;
    switch (new_state) {
    case ModuleState::loaded:
    case ModuleState::starting:
        info.state = SCE_KERNEL_MODULE_STATE_READY;
        break;
    case ModuleState::resident:
        info.state = SCE_KERNEL_MODULE_STATE_STARTED;
        break;
    default:
        info.state = SCE_KERNEL_MODULE_STATE_ENDED;
        break;
    }
}

std::optional<SceKernelModuleInfo> KernelState::find_module_by_addr(Address address) {
    const auto lock = std::lock_guard(mutex);
    for (auto &[_, mod] : loaded_modules) {
        for (auto &seg : mod->info.segments) {
            if (!seg.size)
                continue;
            if (seg.vaddr.address() <= address && address <= seg.vaddr.address() + seg.memsz) {
                return mod->info;
            }
        }
    }
    return std::nullopt;
}

bool KernelState::is_read_only_module_range(Address address, uint32_t size) {
    const auto lock = std::lock_guard(mutex);
    const uint64_t end = static_cast<uint64_t>(address) + size;
    for (const auto &[_, mod] : loaded_modules) {
        for (const auto &seg : mod->info.segments) {
            const uint64_t seg_start = seg.vaddr.address();
            if (address < seg_start + seg.memsz && seg_start < end && !(seg.perms & MODULE_SEGMENT_PERM_W))
                return true;
        }
    }
    return false;
}

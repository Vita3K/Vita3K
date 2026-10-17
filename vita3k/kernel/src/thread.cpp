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

#include <cpu/state.h>
#include <kernel/thread/thread_state.h>

#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <mem/ptr.h>
#include <util/align.h>

#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

// The priority a thread created with priority runs at. The default range stands for the game's own.
static int created_priority(int priority) {
    if (priority >= SCE_KERNEL_HIGHEST_DEFAULT_PRIORITY && priority <= SCE_KERNEL_LOWEST_DEFAULT_PRIORITY)
        return priority - SCE_KERNEL_DEFAULT_PRIORITY + SCE_KERNEL_GAME_DEFAULT_PRIORITY_ACTUAL;
    assert(priority >= 0 && priority <= 255);
    return priority;
}

// The registers each run of a thread starts with
static CPUContext initial_context(Address stack_top) {
    CPUContext ctx;
    // A Vita starts every thread with these in r2 to r12, and some games rely on r9 not being 0
    std::fill(ctx.cpu_registers.begin() + 2, ctx.cpu_registers.begin() + 13, 0xDEADBEEF);
    ctx.set_sp(stack_top);
    ctx.fpscr = SCE_KERNEL_THREAD_INITIAL_FPSCR;
    return ctx;
}

// Puts the fill value in the d registers the kernel doesn't keep when it resumes a thread
static void fill_unkept_vfp(CPUContext &ctx) {
    for (std::size_t d = 0; d < 32; d++) {
        if (d == 2 || d == 3 || (d >= 8 && d <= 15))
            continue;
        ctx.fpu_registers[2 * d] = std::bit_cast<float>(SCE_KERNEL_VFP_REGISTER_FILL_LOW);
        ctx.fpu_registers[2 * d + 1] = std::bit_cast<float>(SCE_KERNEL_VFP_REGISTER_FILL_HIGH);
    }
}

static bool thread_event_targets(const ThreadEventRegistration &registration, SceUID thread_id, SceUID process_id) {
    if (registration.target == SCE_KERNEL_THREAD_EVENT_TARGET_ALL)
        return true;
    if (registration.target == SCE_KERNEL_THREAD_EVENT_TARGET_PROCESS)
        return registration.process_id != 0 && registration.process_id == process_id;
    return registration.target == thread_id;
}

// Capture TLS configuration once at creation so thread setup uses a consistent process snapshot.
ThreadState::ThreadState(SceUID id, KernelState &kernel, MemState &mem, CPUStatePtr cpu, const char *name, Address entry_point, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr)
    : ThreadState(id, kernel, mem, std::move(cpu), name, entry_point, init_priority, affinity_mask, stack_size, attr, kernel.get_thread_tls_info(mem)) {}

ThreadState::ThreadState(SceUID id, KernelState &kernel, MemState &mem, CPUStatePtr cpu, const char *name, Address entry_point, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr, const ThreadTlsInfo &tls_info)
    : WithUidClass(SCE_KERNEL_ATTR_TH_FIFO, name)
    , id(id)
    , entry_point(entry_point)
    , thread_attr(attr | SCE_KERNEL_THREAD_ATTR_USER)
    , stack_size(align(stack_size, KiB(4)))
    , stack(alloc_block(mem, this->stack_size, fmt::format("Stack for thread {} (#{})", name, id).c_str()))
    , tls(alloc_block(mem, SCE_KERNEL_TLS_SIZE + tls_info.total_size, fmt::format("TLS for thread {} (#{})", name, id).c_str()))
    , cpu(std::move(cpu))
    , init_priority(created_priority(init_priority))
    , init_affinity_mask(affinity_mask)
    , kernel(kernel)
    , mem(mem)
    , priority(this->init_priority)
    , affinity_mask(affinity_mask) {
    if (const auto identity = kernel.get_process_identity(mem))
        process_id = identity->pid;
    uid = id;
    sched.priority = priority;
    sched.affinity_mask = affinity_mask;
    memset(stack.get_ptr<void>().get(mem), 0xcc, this->stack_size);
    memset(tls.get_ptr<void>().get(mem), 0, SCE_KERNEL_TLS_SIZE + tls_info.total_size);

    tls_slot(TLS_THREAD_ID) = id;
    tls_slot(TLS_SP_TOP) = stack.get() + this->stack_size;
    tls_slot(TLS_SP_BOTTOM) = stack.get();
    // A Vita starts every thread with a different random value in each of these. These are the
    // values one thread had on a PS Vita TV, the same for every thread so runs repeat.
    tls_slot(TLS_RESERVED_6) = static_cast<int>(0xFEFA7314);
    tls_slot(TLS_STACK_CHECK_GUARD) = static_cast<int>(0xC325C2A7);
    tls_slot(TLS_CURRENT_PRIORITY) = priority;
    tls_slot(TLS_CPU_AFFINITY_MASK) = affinity_mask;

    const Ptr<uint8_t> user_tls_ptr = tls.get_ptr<uint8_t>() + SCE_KERNEL_TLS_SIZE;
    this->cpu->set_tpidruro(user_tls_ptr.address());
    if (tls_info.address) {
        assert(tls_info.initialized_size <= tls_info.total_size);
        memcpy(user_tls_ptr.get(mem), tls_info.address.get(mem), tls_info.initialized_size);
    }
}

int ThreadState::start(SceSize arglen, const Ptr<void> argp, bool run_entry_callback) {
    const std::lock_guard<std::mutex> thread_lock(thread_mutex);
    if (status != ThreadStatus::dormant)
        return SCE_KERNEL_ERROR_NOT_DORMANT;
    run_start_callback = run_entry_callback;
    returned_value = SCE_KERNEL_ERROR_NOT_DORMANT;
    // Vita3K runs every thread as CPU 0, and a later start keeps the CPU fields
    if (last_cpu == -1) {
        last_cpu = 0;
        change_cpu_count = 0;
    }
    // A start clears a callback notification the thread's last run left, which its end keeps
    callback_pending = false;
    // Each run starts at the priority and on the cores the thread was created with, and its TLS
    // shows them
    priority = init_priority;
    affinity_mask = init_affinity_mask;
    kernel.sched.change_priority(*this, priority);
    kernel.sched.change_affinity(*this, affinity_mask, Scheduler::current());
    tls_slot(TLS_CURRENT_PRIORITY) = priority;
    tls_slot(TLS_CPU_AFFINITY_MASK) = affinity_mask;
    // A thread starts with TPIDRURW at 0, also when it starts again
    CPUContext ctx = initial_context(stack.get() + stack_size);
    // The entry gets the size of the argument data and its copy on the stack, or null for none
    Address data_addr = 0;
    if (argp && arglen > 0) {
        data_addr = ctx.get_sp() - align(arglen, 8);
        ctx.set_sp(data_addr);
        memcpy(Ptr<uint8_t>(data_addr).get(mem), argp.get(mem), arglen);
    }
    ctx.place_call(mem, entry_point, cpu->return_pc, { arglen, data_addr });
    cpu->set_context(ctx);

    kernel.sched.make_ready(*this, Scheduler::current());
    update_status(ThreadStatus::running);
    return SCE_KERNEL_OK;
}

void ThreadState::set_startup_callback(std::function<void()> callback) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    startup_callback = std::move(callback);
}

void ThreadState::exit(SceInt32 status) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    request_ending(Ending::exit);
    returned_value = static_cast<uint32_t>(status);
}

void ThreadState::exit_delete(SceInt32 status) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    request_ending(Ending::exit_delete);
    returned_value = static_cast<uint32_t>(status);
}

void ThreadState::remove() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    request_ending(Ending::remove);
    // A dormant thread is gone at once
    if (status == ThreadStatus::dormant)
        update_status(ThreadStatus::deleted);
    else if (status == ThreadStatus::running)
        cpu->request_stop();

    kernel.sched.leave(*this);
    // Wake the thread if it is parked dormant, held before its guest code or blocked in a wait
    cv.notify_all();
}

SceInt32 ThreadState::remove_dormant() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    if (status != ThreadStatus::dormant)
        return SCE_KERNEL_ERROR_NOT_DORMANT;
    // A dormant thread is gone at once, and the status change wakes its parked host thread to end
    request_ending(Ending::remove);
    kernel.sched.leave(*this);
    update_status(ThreadStatus::deleted);
    return SCE_KERNEL_OK;
}

namespace {
// Sets the current CPU state of the host thread for signal handlers, and puts the previous one
// back at the end of the scope
struct CurrentCpuState {
    CPUState *const previous = get_current_cpu_state();
    explicit CurrentCpuState(CPUState &state) { set_current_cpu_state(&state); }
    ~CurrentCpuState() { set_current_cpu_state(previous); }
};
} // namespace

void ThreadState::run_loop() {
    // Signal handlers find the thread's CPU for the whole host thread, also while the thread ends
    // outside run_guest
    const CurrentCpuState current_cpu(*cpu);
    struct CurrentThreadGuard {
        ThreadState *previous = Scheduler::current();
        ~CurrentThreadGuard() { Scheduler::set_current(previous); }
    } current_thread_guard;
    Scheduler::set_current(this);

    std::unique_lock<std::mutex> lock(thread_mutex);
    do {
        // A thread that returns from its entry ends like one that exits, end handler included
        if (const std::optional<uint32_t> returned = run_guest(lock, false)) {
            returned_value = *returned;
            request_ending(Ending::exit);
        }
    } while (finish_run(lock));
}

bool ThreadState::finish_run(std::unique_lock<std::mutex> &lock) {
    // The thread is ending. One that ran ends here: an exit leaves it dormant, while a delete
    // makes it gone for guest calls before its end waiters wake.
    if (status != ThreadStatus::dormant && status != ThreadStatus::deleted) {
        ThreadEventRegistration end_event;
        {
            const std::lock_guard<std::mutex> event_lock(kernel.thread_event_mutex);
            end_event = kernel.thread_event_end;
        }
        if (ending != Ending::remove && end_event.handler && thread_event_targets(end_event, id, process_id)) {
            // The thread is RUNNING here, since wait() puts it back to RUNNING. The handler runs
            // guest code on it, which a pending ending would end at once, and an exit in the
            // handler must not change the exit status.
            const uint32_t old_returned_value = returned_value;
            const Ending old_ending = ending;
            set_ending(Ending::none);
            lock.unlock();
            const int ret = run_callback(end_event.handler.address(), { SCE_KERNEL_THREAD_EVENT_TYPE_END, static_cast<uint32_t>(id), 0, end_event.common });
            if (ret != 0)
                LOG_WARN("Thread end event handler returned {}", log_hex(ret));
            lock.lock();
            returned_value = old_returned_value;
            // Keep a stronger request made while the handler ran, like a teardown's remove
            request_ending(old_ending);
        }

        lock.unlock();
        // A mutex or a write lock the thread still holds goes to its next waiter, and the
        // event flags it holds are free again
        kernel.objects.for_each<HeavyMutex>([&](Mutex &mutex) { mutex.release_ended_owner(*this); });
        kernel.objects.for_each<RWLock>([&](RWLock &rwlock) { rwlock.release_ended_writer(*this); });
        kernel.objects.for_each<EventFlag>([&](EventFlag &flag) { flag.release_ended_holder(*this); });
        // The callbacks the thread created end with it, with their pending notifications
        while (const CallbackPtr cb = kernel.objects.find_if<Callback>([&](const Callback &c) { return c.thread_id == id; }))
            kernel.objects.remove<Callback>(cb->uid, id);
        // The end waiters see the status and the exit status together. Both locks stay held until
        // they are woken, so a start can't come in between.
        const auto end_guard = this->lock();
        lock.lock();
        if (ending == Ending::exit)
            kernel.sched.block(*this);
        else
            kernel.sched.leave(*this);
        update_status(ending == Ending::exit ? ThreadStatus::dormant : ThreadStatus::deleted);
        end_waiters.wake_if([&](auto &waiter) {
            if (waiter.entry.exit_status)
                *waiter.entry.exit_status = static_cast<SceInt32>(returned_value);
            return true;
        });
    }
    if (ending != Ending::exit)
        return false;
    // The thread is dormant now, and the next run_guest parks it until a start or a delete
    set_ending(Ending::none);
    return true;
}

std::optional<uint32_t> ThreadState::run_guest(std::unique_lock<std::mutex> &lock, bool from_kernel_call) {
    // Guest code runs with this CPU as the current CPU state, and a nested call puts the outer one
    // back when it returns
    const CurrentCpuState current_cpu(*cpu);
    // Whether this level's guest code last stopped right after a kernel call, which a ForVM hold
    // before its next guest code reports. Each level has its own, a nested call doesn't change it.
    bool after_kernel_call = from_kernel_call;
    while (true) {
        // Park until the thread runs: dormant between starts, or busy elsewhere for a call that
        // another host thread makes
        cv.wait(lock, [&] { return status == ThreadStatus::running || exiting(); });
        if (exiting())
            return std::nullopt;

        // The thread start event runs once per start
        if (std::exchange(run_start_callback, false)) {
            ThreadEventRegistration start_event;
            {
                const std::lock_guard<std::mutex> event_lock(kernel.thread_event_mutex);
                start_event = kernel.thread_event_start;
            }
            if (start_event.handler && thread_event_targets(start_event, id, process_id)) {
                lock.unlock();
                const int ret = run_callback(start_event.handler.address(), { SCE_KERNEL_THREAD_EVENT_TYPE_START, static_cast<uint32_t>(id), 0, start_event.common });
                if (ret != 0)
                    LOG_WARN("Thread start event handler returned {}", log_hex(ret));
                lock.lock();
            }
        }

        if (auto callback = std::exchange(startup_callback, {})) {
            lock.unlock();
            callback();
            lock.lock();
            if (exiting())
                return std::nullopt;
        }

        // After the start event, which runs as a nested call, so this level's own value is published
        stopped_after_kernel_call = after_kernel_call;
        stop_for_holds(lock);
        if (exiting())
            return std::nullopt;
        parked = true;
        cv.notify_all();
        lock.unlock();
        const bool has_core = kernel.sched.wait_for_core(*this);
        lock.lock();
        parked = false;
        if (!has_core || held() || exiting() || status != ThreadStatus::running)
            continue;
        const bool step = step_requested;

        lock.unlock();
        const GuestExit exit = cpu->run(step ? CPUState::RunMode::single_step : CPUState::RunMode::run);
        if (step) {
            lock.lock();
            // A stop request made before the step ends it before its instruction, so the step goes
            // again after the holds, unless the debugger lets the thread go meanwhile
            if (exit.kind == GuestExit::Kind::stopped && !exit.debugger_stop)
                continue;
            // The step is taken, so a call that a stepped import makes doesn't step too
            step_requested = false;
            lock.unlock();
        }

        // In this order, also when the import ended the thread: the import, the exclusive monitor,
        // the abort handler, then the debugger's hold
        switch (exit.kind) {
        case GuestExit::Kind::import:
            cpu->write_call_result(kernel.call_import(*cpu, exit.value, id));
            cpu->clear_exclusive();
            after_kernel_call = true;
            break;
        case GuestExit::Kind::stopped:
            after_kernel_call = false;
            break;
        case GuestExit::Kind::silent_hill_intro_wait:
            wait_for_silent_hill_intro();
            cpu->clear_exclusive();
            after_kernel_call = false;
            break;
        case GuestExit::Kind::returned:
            break;
        }
        // A host fault on protected guest memory, in guest code or in the import's host code
        if (const std::optional<Address> fault = cpu->take_abort())
            dispatch_abort(*fault);
        lock.lock();
        if (exit.debugger_stop)
            debugger_hold = true;
        if (exit.kind == GuestExit::Kind::returned)
            return exit.value;
        // A thread that doesn't run here anymore parks again at the top
    }
}

std::optional<uint32_t> ThreadState::enter_guest(std::unique_lock<std::mutex> &lock, CPUContext ctx, Address fn, std::initializer_list<uint32_t> args) {
    ctx.place_call(mem, fn, cpu->return_pc, args);
    cpu->set_context(ctx);
    // A call runs inside a kernel call, so a hold before its first instruction finds the thread there
    return run_guest(lock, true);
}

void ThreadState::wait_for_silent_hill_intro() {
    constexpr Address intro_thread_address = 0x816CCF0C;
    if (!is_valid_addr(mem, intro_thread_address) || !is_valid_addr(mem, intro_thread_address + sizeof(SceUID) - 1)) {
        LOG_ERROR("[SH-EXPERIMENT] Cannot read the intro thread ID at {:08X}", intro_thread_address);
        return;
    }
    const SceUID intro_id = *Ptr<const SceUID>(intro_thread_address).get(mem);
    if (intro_id <= 0 || intro_id == id) {
        LOG_WARN("[SH-EXPERIMENT] No valid intro thread to wait for: tid={} intro_tid={}", id, intro_id);
        return;
    }
    const ThreadStatePtr intro = kernel.get_thread(intro_id);
    if (!intro)
        return;
    const ThreadStatePtr waiter = kernel.get_thread(id);
    if (!waiter) {
        LOG_WARN("[SH-EXPERIMENT] Waiting thread {} is stopping", id);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const SceInt32 result = intro->wait_for_thread_end(waiter, nullptr, start + std::chrono::seconds(20), false);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (result == SCE_KERNEL_ERROR_THREAD_STOPPED) {
        LOG_WARN("[SH-EXPERIMENT] Intro wait interrupted after {} ms because tid={} is stopping", elapsed_ms, id);
    } else if (result != SCE_KERNEL_OK) {
        LOG_ERROR("[SH-EXPERIMENT] Intro wait failed after {} ms: result={:08X}", elapsed_ms, static_cast<uint32_t>(result));
    }
}

uint32_t ThreadState::call_guest(Address fn, std::initializer_list<uint32_t> args) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    const CPUContext caller = cpu->get_context();
    const std::optional<uint32_t> returned = enter_guest(lock, caller, fn, args);
    // A plain function call returns with the registers the function leaves. Only the return point
    // place_call replaced comes back: PC, LR, SP below the stack arguments, and the CPSR's state.
    CPUContext ctx = cpu->get_context();
    ctx.set_sp(caller.get_sp());
    ctx.set_lr(caller.get_lr());
    ctx.set_pc(caller.get_pc() | caller.thumb());
    ctx.cpsr = caller.cpsr;
    cpu->set_context(ctx);
    // A call the thread's end cut short returns the exit status
    return returned.value_or(returned_value);
}

uint32_t ThreadState::run_callback(Address fn, std::initializer_list<uint32_t> args) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    CPUContext saved = cpu->get_context();
    const uint32_t tpidruro = cpu->get_tpidruro();
    CPUContext entry = initial_context(saved.get_sp());
    // The callback sees the thread's TPIDRURW, and the thread gets its own value back after it
    entry.tpidrurw = saved.tpidrurw;
    const int vfp_exception = std::exchange(tls_slot(TLS_VFP_EXCEPTION), 0);
    const std::optional<uint32_t> returned = enter_guest(lock, entry, fn, args);
    // It returns through the kernel, which resumes the thread from the save it took before. d2 and
    // d3 are s4 to s7, which keep the callback's values.
    const CPUContext end = cpu->get_context();
    std::copy_n(end.fpu_registers.begin() + 4, 4, saved.fpu_registers.begin() + 4);
    fill_unkept_vfp(saved);
    cpu->set_context(saved);
    cpu->set_tpidruro(tpidruro);
    tls_slot(TLS_VFP_EXCEPTION) = vfp_exception;
    return returned.value_or(returned_value);
}

void ThreadState::dispatch_abort(Address fault_addr) {
    CPUState &cpu = *this->cpu;
    if (!kernel.is_primary_address_space(mem)) {
        LOG_ERROR("Stopping secondary thread {} after guest memory fault at {}", id, log_hex(fault_addr));
        exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return;
    }
    // DABT = type 0
    const Address handler = kernel.exception_handlers[0].load();
    if (!handler)
        return;

    // The handler reads a KuKernelAbortContext on the stack: r0 to r12, sp, lr, pc and the fault
    // address. protect_tree already unprotected the page and the CPU may have run past the faulting
    // instruction, so the call is only a notification and nothing is restored from the context.
    const uint32_t ctx_size = 17 * 4;
    const uint32_t sp_orig = cpu.get_sp();
    const uint32_t sp_aligned = align_down(sp_orig - ctx_size, 8);

    auto *ctx = Ptr<uint32_t>(sp_aligned).get(cpu.mem);
    for (int i = 0; i < 13; i++)
        ctx[i] = cpu.get_reg(i);
    ctx[13] = sp_aligned + ctx_size;
    ctx[14] = cpu.get_lr();
    ctx[15] = cpu.get_pc();
    ctx[16] = fault_addr;

    LOG_DEBUG("DABT handler=0x{:08X} FAR=0x{:08X} PC=0x{:08X} SP=0x{:08X} sp_aligned=0x{:08X}",
        handler, fault_addr, ctx[15], sp_orig, sp_aligned);

    // The handler interrupts guest code, which goes on with all its registers
    const CPUContext interrupted = cpu.get_context();
    call_guest(handler, { sp_aligned });
    cpu.set_context(interrupted);
}

uint32_t ThreadState::start_and_wait(SceSize args, const Ptr<void> argp) {
    ThreadStatePtr caller;
    if (ThreadState *const current = Scheduler::current())
        caller = current->kernel.get_thread(current->id);
    ThreadHostWait host_wait(std::move(caller));
    start(args, argp);
    std::unique_lock<std::mutex> lock(thread_mutex);
    cv.wait(lock, [&] { return status == ThreadStatus::dormant || status == ThreadStatus::deleted; });
    return returned_value;
}

void ThreadState::update_status(ThreadStatus status) {
    this->status = status;
    cv.notify_all();
}

SceInt32 ThreadState::delay_until(Deadline deadline, bool callbacks) {
    while (true) {
        SceInt32 r = wait({ .type = SCE_KERNEL_WAITTYPE_DELAY, .callbacks = callbacks }, deadline);
        if (r == SCE_KERNEL_ERROR_NOTIFY_CALLBACK)
            r = run_callbacks();
        // Reaching the deadline is the expected outcome of a delay
        if (r == SCE_KERNEL_ERROR_WAIT_TIMEOUT)
            return SCE_KERNEL_OK;
        if (r != SCE_KERNEL_OK)
            return r;
    }
}

SceInt32 ThreadState::wait_for_signal(SceUInt32 *timeout, bool callbacks) {
    const auto take_signal = [this] {
        const std::lock_guard<std::mutex> lock(thread_mutex);
        return std::exchange(signal_pending, false);
    };
    // A signal sent before ends the wait at once, with the timeout untouched
    if (take_signal())
        return SCE_KERNEL_OK;
    const Deadline deadline = deadline_from(timeout);
    SceInt32 r = SCE_KERNEL_OK;
    while (!take_signal()) {
        r = wait({ SCE_KERNEL_WAITTYPE_SIGNAL, SCE_KERNEL_SIGNAL_WAIT_ID, callbacks }, deadline);
        if (r == SCE_KERNEL_ERROR_NOTIFY_CALLBACK)
            r = run_callbacks();
        if (r != SCE_KERNEL_OK)
            break;
    }
    writeback_timeout(timeout, deadline);
    return r;
}

SceInt32 ThreadState::send_signal() {
    {
        const std::lock_guard<std::mutex> lock(thread_mutex);
        if (signal_pending)
            return SCE_KERNEL_ERROR_ALREADY_SENT;
        signal_pending = true;
    }
    wake();
    return SCE_KERNEL_OK;
}

ThreadStatus ThreadState::get_status() const {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return shown_status();
}

ThreadStatus ThreadState::shown_status() const {
    // A ForVM suspend shows once the thread has stopped for it, and the host's holds never show
    if (status == ThreadStatus::running && vm_suspend_count > 0 && parked)
        return ThreadStatus::suspended;
    return status;
}

void ThreadState::set_ending(Ending how) {
    ending = how;
    if (how != Ending::none)
        step_requested = false;
}

bool ThreadState::held() const {
    return !exiting() && (debugger_hold || vm_suspend_count > 0 || kernel.is_threads_paused());
}

void ThreadState::stop_for_holds(std::unique_lock<std::mutex> &lock) {
    if (!held())
        return;
    kernel.sched.block(*this);
    parked = true;
    cv.notify_all();
    // The holds can change while the thread waits
    cv.wait(lock, [&] { return !held(); });
    parked = false;
}

int ThreadState::stack_free_size() const {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    // A dormant thread's whole stack is free, a started one's is free below its stack pointer
    if (status == ThreadStatus::dormant)
        return stack_size;
    return static_cast<int>(cpu->get_sp() - stack.get());
}

ThreadState::HostWait::HostWait(ThreadState &thread, std::optional<WaitTarget> shown)
    : thread(thread) {
    const std::lock_guard<std::mutex> lock(thread.thread_mutex);
    thread.kernel.sched.block(thread);
    thread.host_waiting = true;
    if (shown) {
        thread.wait_target = *shown;
        thread.update_status(ThreadStatus::waiting);
    } else {
        thread.cv.notify_all();
    }
}

ThreadState::HostWait::~HostWait() {
    const std::lock_guard<std::mutex> lock(thread.thread_mutex);
    thread.host_waiting = false;
    if (thread.status == ThreadStatus::waiting) {
        thread.wait_target = {};
        thread.update_status(ThreadStatus::running);
    }
    if (!thread.exiting())
        thread.kernel.sched.make_ready(thread, Scheduler::current());
}

uint64_t ThreadState::next_display_wait(uint64_t next_vblank, int vcount) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    last_vblank_waited = std::max(next_vblank, last_vblank_waited + vcount);
    return last_vblank_waited;
}

SceInt32 ThreadState::wait_for_thread_end(const ThreadStatePtr &waiter, SceInt32 *exit_status, Deadline deadline, bool callbacks) {
    auto end_guard = this->lock();
    {
        const std::lock_guard<std::mutex> lock(thread_mutex);
        if (status == ThreadStatus::dormant || status == ThreadStatus::deleted) {
            if (exit_status)
                *exit_status = static_cast<SceInt32>(returned_value);
            return SCE_KERNEL_OK;
        }
    }
    return end_waiters.wait(end_guard, waiter, { SCE_KERNEL_WAITTYPE_WAITTHEND, id, callbacks }, { exit_status }, deadline);
}

SceInt32 ThreadState::wait(WaitTarget target, Deadline deadline) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    const auto woken = [&] { return wait_over(); };
    wait_target = target;
    update_status(ThreadStatus::waiting);
    kernel.sched.block(*this);
    bool satisfied = true;
    if (deadline == Deadline::max())
        cv.wait(lock, woken);
    else
        satisfied = cv.wait_until(lock, deadline, woken);
    // Before the call writes its result to the registers. A thread something holds goes on to its
    // holds, which keep it from its callbacks and its code.
    update_status(ThreadStatus::running);
    const bool callbacks_due = callback_ends_wait();
    wait_target = {};
    SceInt32 result;
    if (exiting()) {
        result = SCE_KERNEL_ERROR_THREAD_STOPPED;
    } else {
        kernel.sched.make_ready(*this, Scheduler::current());
        wake_pending = false;
        result = callbacks_due ? SCE_KERNEL_ERROR_NOTIFY_CALLBACK : satisfied ? SCE_KERNEL_OK
                                                                              : SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    }
    return result;
}

SceInt32 ThreadState::run_callbacks() {
    process_callbacks();
    const std::lock_guard<std::mutex> lock(thread_mutex);
    // The thread exited or was deleted during the callbacks, so the wait must not complete
    if (exiting())
        return SCE_KERNEL_ERROR_THREAD_STOPPED;
    // The callbacks may have changed what the caller waits for, so it rechecks before waiting again
    return SCE_KERNEL_OK;
}

void ThreadState::wake() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    wake_pending = true;
    if (status == ThreadStatus::waiting && wait_target.type != 0)
        kernel.sched.make_ready(*this, Scheduler::current());
    cv.notify_all();
}

void ThreadState::notify_callback(Callback &cb, SceInt32 arg) {
    notify_callback(cb, SCE_UID_INVALID_UID, arg);
}

void ThreadState::notify_callback(Callback &cb, SceUID notifier_id, SceInt32 arg) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    cb.pending.notifier_id = notifier_id;
    cb.pending.arg = arg;
    ++cb.pending.count;
    // Every notify reaches the owner, also one of a deleted callback that still runs
    callback_pending = true;
    if (status == ThreadStatus::waiting && callback_ends_wait())
        kernel.sched.make_ready(*this, Scheduler::current());
    cv.notify_all();
}

void ThreadState::notify_callback_and_wait(Callback &cb, SceInt32 arg) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    cb.pending.notifier_id = SCE_UID_INVALID_UID;
    cb.pending.arg = arg;
    ++cb.pending.count;
    callback_pending = true;
    if (status == ThreadStatus::waiting && callback_ends_wait())
        kernel.sched.make_ready(*this, Scheduler::current());
    cv.notify_all();
    cv.wait(lock, [&] {
        return exiting() || status == ThreadStatus::dormant || status == ThreadStatus::deleted
            || (cb.running_count == 0 && (cb.pending.count == 0 || cb.deleted));
    });
}

void ThreadState::cancel_callback(Callback &cb) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    cb.pending = {};
}

Callback::Notification ThreadState::callback_notifications(const Callback &cb) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return cb.pending;
}

bool ThreadState::delete_callback(Callback &cb, SceUID deleter) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    if (std::exchange(cb.deleted, true))
        return false;
    // A run going on keeps the UID, and the end of the last run removes it
    const bool remove_now = cb.running_count == 0;
    lock.unlock();
    if (remove_now)
        kernel.objects.remove<Callback>(cb.uid, deleter);
    return true;
}

bool ThreadState::has_pending_callbacks() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return callback_pending;
}

SceUInt32 ThreadState::process_callbacks() {
    std::unique_lock<std::mutex> lock(thread_mutex);
    // The pass clears the flag first, so a notify during the pass leaves it set
    if (!std::exchange(callback_pending, false))
        return 0;
    lock.unlock();
    SceUInt32 processed = 0;
    SceUID last = 0;
    // The thread's callbacks in UID order, which is their creation order. The next one is looked up
    // after each run, so a pass inside a callback can't disturb this one.
    while (const CallbackPtr cb = kernel.objects.find_if<Callback>([&](const Callback &c) { return c.uid > last && c.thread_id == id; })) {
        last = cb->uid;
        lock.lock();
        if (cb->deleted || cb->pending.count == 0) {
            lock.unlock();
            continue;
        }
        const Callback::Notification notification = std::exchange(cb->pending, {});
        ++cb->running_count;
        lock.unlock();
        const uint32_t ret = run_callback(cb->cb_func.address(),
            { static_cast<uint32_t>(notification.notifier_id), notification.count, static_cast<uint32_t>(notification.arg), cb->userdata.address() });
        ++processed;
        lock.lock();
        --cb->running_count;
        // A callback that exits the thread ends the pass, and the thread's end deletes its callbacks
        // with their notifications. The call then gives the exit status, not a return value.
        const bool ending = exiting();
        // A nonzero return deletes the callback. A delete during the run takes effect once the last
        // run ends.
        if (!ending && ret != 0)
            cb->deleted = true;
        const bool remove_now = cb->deleted && cb->running_count == 0;
        lock.unlock();
        if (remove_now)
            kernel.objects.remove<Callback>(cb->uid, id);
        if (ending)
            break;
    }
    return processed;
}

std::optional<SceKernelThreadInfo> ThreadState::info() {
    const auto identity = kernel.get_process_identity(mem);
    if (!identity) {
        LOG_ERROR("Cannot report process ID for thread {}: no process identity", id);
        return std::nullopt;
    }
    const std::lock_guard<std::mutex> lock(thread_mutex);
    SceKernelThreadInfo info{};
    info.processId = identity->pid;
    std::ranges::copy(name, info.name);
    info.attr = thread_attr;
    info.stack = Ptr<void>(stack.get());
    info.stackSize = stack_size;
    info.initPriority = init_priority;
    info.currentPriority = priority;
    info.initCpuAffinityMask = init_affinity_mask;
    info.currentCpuAffinityMask = affinity_mask;
    info.entry = SceKernelThreadEntry(entry_point);
    // A thread whose kernel wait is over is READY until it goes on, and waits on nothing, like on a
    // Vita, where the waker ends the wait. A host wait ends with its host call and stays WAITING.
    const bool ready = status == ThreadStatus::waiting && !host_waiting && wait_over();
    const WaitTarget reported = ready ? WaitTarget{} : wait_target;
    info.status = ready ? SCE_KERNEL_THREAD_STATUS_READY : std::to_underlying(shown_status());
    info.waitType = reported.callbacks ? reported.type | SCE_KERNEL_WAITTYPE_CB_BIT : reported.type;
    info.waitId = reported.id;
    info.exitStatus = returned_value;
    info.fNotifyCallback = callback_pending ? 1 : 0;
    info.currentCpuId = status == ThreadStatus::running ? last_cpu : -1;
    info.lastExecutedCpuId = last_cpu;
    info.changeCpuCount = change_cpu_count;
    if (kernel.sched.is_enabled()) {
        const Scheduler::Info scheduler_info = kernel.sched.info(*this);
        info.currentCpuId = scheduler_info.current_cpu;
        info.lastExecutedCpuId = scheduler_info.last_cpu;
        if (status == ThreadStatus::running) {
            if (scheduler_info.state == Scheduler::State::ready)
                info.status = SCE_KERNEL_THREAD_STATUS_READY;
            else if (scheduler_info.state == Scheduler::State::standby)
                info.status = SCE_KERNEL_THREAD_STATUS_STANDBY;
        }
    }
    return info;
}

int ThreadState::get_priority() const {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return priority;
}

SceInt32 ThreadState::get_permission() const {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return permission;
}

int ThreadState::change_priority(int new_priority) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    tls_slot(TLS_CURRENT_PRIORITY) = new_priority;
    kernel.sched.change_priority(*this, new_priority);
    return std::exchange(priority, new_priority);
}

SceInt32 ThreadState::change_permission(SceInt32 new_permission) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return std::exchange(permission, new_permission);
}

SceInt32 ThreadState::change_affinity_mask(SceInt32 new_affinity_mask) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    tls_slot(TLS_CPU_AFFINITY_MASK) = new_affinity_mask;
    kernel.sched.change_affinity(*this, new_affinity_mask, Scheduler::current());
    return std::exchange(affinity_mask, new_affinity_mask);
}

void ThreadState::set_suspended(bool suspended) {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    debugger_hold = suspended;
    // A step the thread didn't take doesn't outlive the debugger's next call
    step_requested = false;
    if (suspended)
        kernel.sched.kick(*this);
    if (suspended && runs())
        cpu->request_stop();
    cv.notify_all();
}

bool ThreadState::step() {
    std::unique_lock<std::mutex> lock(thread_mutex);
    // A pause or a ForVM suspend holds the thread, so it doesn't step. One that comes after this
    // check delays the step until it ends.
    if (kernel.is_threads_paused() || vm_suspend_count > 0)
        return false;
    // A thread with no run, or one that is ending, has no instruction to step, and the wait ends
    // once it is dormant or deleted
    step_requested = (status == ThreadStatus::running || status == ThreadStatus::waiting) && !exiting();
    debugger_hold = false;
    cv.notify_all();
    // The thread holds for the debugger again after the instruction
    cv.wait(lock, [&] { return (debugger_hold && parked) || status == ThreadStatus::dormant || status == ThreadStatus::deleted; });
    return true;
}

void ThreadState::wait_until_not_running() {
    std::unique_lock<std::mutex> lock(thread_mutex);
    cv.wait(lock, [&] { return !runs(); });
}

bool ThreadState::stopped_at_breakpoint() const {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    return debugger_hold && parked;
}

void ThreadState::pause_changed() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    if (kernel.is_threads_paused())
        kernel.sched.kick(*this);
    if (kernel.is_threads_paused() && runs())
        cpu->request_stop();
    cv.notify_all();
}

int ThreadState::vm_suspend() {
    std::unique_lock<std::mutex> lock(thread_mutex);
    if (status == ThreadStatus::dormant)
        return SCE_KERNEL_ERROR_DORMANT;
    const int count = ++vm_suspend_count;
    kernel.sched.kick(*this);
    if (runs())
        cpu->request_stop();
    cv.notify_all();
    // Like on a Vita, return once the thread has stopped, so its context holds still
    cv.wait(lock, [&] { return parked || status != ThreadStatus::running || vm_suspend_count == 0 || exiting(); });
    return count;
}

int ThreadState::vm_resume() {
    const std::lock_guard<std::mutex> lock(thread_mutex);
    // Like on a Vita, a dormant thread fails before the count does
    if (status == ThreadStatus::dormant)
        return SCE_KERNEL_ERROR_DORMANT;
    if (vm_suspend_count == 0)
        return SCE_KERNEL_ERROR_VM_NOT_SUSPENDED;
    // The thread's holds wait for the last resume, and so may a suspend that waits for it to stop
    if (--vm_suspend_count == 0)
        cv.notify_all();
    return vm_suspend_count;
}

SceInt32 ThreadState::get_vm_context(CPUContext &context, bool &in_kernel_call) {
    std::unique_lock<std::mutex> lock(thread_mutex);
    // A thread whose wait timed out while suspended stops on its way back to its code
    cv.wait(lock, [&] { return parked || status != ThreadStatus::running || vm_suspend_count == 0 || exiting(); });
    if (vm_suspend_count == 0)
        return SCE_KERNEL_ERROR_NOT_SUSPENDED;
    context = cpu->get_context();
    // Inside a kernel call means waiting, or held on the way back from one
    in_kernel_call = status == ThreadStatus::waiting || (parked && stopped_after_kernel_call);
    return SCE_KERNEL_OK;
}

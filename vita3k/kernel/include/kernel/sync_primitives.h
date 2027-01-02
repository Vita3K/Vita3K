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

#pragma once

#include <kernel/kernel_object.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <kernel/waitable.h>
#include <util/intrusive_list.h>

#include <atomic>
#include <condition_variable>
#include <expected>
#include <limits>
#include <memory>
#include <span>
#include <thread>

// Compatibility default for constructors that don't receive a process ID.
constexpr SceUID PROCESS_ID = 1;

// Returns the user data of a system event a thread caused, like a delete: its UID in the high word
// and the process ID in the low word.
constexpr SceUInt64 system_event_user_data(SceUID thread_id) {
    return (static_cast<SceUInt64>(thread_id) << 32) | static_cast<SceUInt32>(PROCESS_ID);
}

constexpr SceUInt64 system_event_user_data(SceUID thread_id, SceUID process_id) {
    return (static_cast<SceUInt64>(thread_id) << 32) | static_cast<SceUInt32>(process_id);
}

// A callback registered to an event, with the notify ID its function gets
struct CallbackRegistration {
    CallbackRegistration(KernelState &kernel, CallbackRef callback, SceUID notify_id)
        : kernel(kernel)
        , callback(std::move(callback))
        , notify_id(notify_id) {}

    // The kernel that finds the callback's owner thread
    KernelState &kernel;
    const CallbackRef callback;
    const SceUID notify_id;
    // The registration's place in the event's list
    IntrusiveLink<CallbackRegistration> event_link;
    // The registration's place in the event's wakes still to do, for an owner that waits on another
    // object
    IntrusiveLink<CallbackRegistration> wake_link;
    // Set by a set's serve walk for the owner it woke, so the set's notify walk skips it. Both run in
    // one hold of the event's lock.
    bool noted = false;
};

class TimerService;

// An object callbacks register to, with its registrations
class RegisterCallback : public WithClass<RegisterCallback, Waitable> {
public:
    // Registers callback, which the object's notifications then reach with notify_id. One callback can
    // be registered more than once.
    SceInt32 register_callback(KernelState &kernel, CallbackRef callback, SceUID notify_id);
    // Removes the first registration of the callback
    SceInt32 unregister_callback(SceUID callback_id);
    // Removes every registration
    SceInt32 unregister_callbacks();

protected:
    using WithClass::WithClass;
    ~RegisterCallback() override;

    // Notifies the registered callbacks with arg and drops the ones that are gone, with the lock held
    // through guard. The waits with callbacks on other objects end after the walk with the lock let
    // go, so the object can change before it returns.
    void notify_event_callbacks(std::unique_lock<std::mutex> &guard, SceInt32 arg);
    // Notes arg to the first callback owner registered, before a set with notification wakes owner,
    // so it runs at the end of its wait, and marks it for the set's notify walk. With owner's lock
    // held.
    void note_callbacks_of(ThreadState &owner, SceInt32 arg);
    // Takes registration off the object and frees it, or leaves it to the wake it still waits for
    void drop_registration(CallbackRegistration &registration);

    // In callback UID order. The object owns them: register_callback makes each with new, and
    // drop_registration or the wake it waits for frees it.
    IntrusiveList<CallbackRegistration, MemberLink<&CallbackRegistration::event_link>> registrations;
    // The registrations whose owner waits on another object and still needs its wake. Every
    // notify walk ends with it empty.
    IntrusiveList<CallbackRegistration, MemberLink<&CallbackRegistration::wake_link>> pending_wakes;
};

// The event part of simple events, message pipes and timers: a bit pattern, the user data of the
// last set, and the waits for bits of the pattern.
class Event : public WithClass<Event, RegisterCallback> {
protected:
    const bool auto_reset;

public:
    SceInt32 wait(ThreadState &thread, SceUInt32 wait_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout, bool callbacks);

    SceInt32 poll(SceUInt32 wait_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data);
    SceInt32 set_or_pulse(SceUInt32 set_pattern, SceUInt64 user_data, bool is_set);
    // Sets or pulses the bits, then notifies the registered callbacks with notify_arg
    SceInt32 set_or_pulse_and_notify(SceUInt32 set_pattern, SceUInt64 user_data, bool is_set, SceInt32 notify_arg);
    SceInt32 clear(SceUInt32 clear_pattern);
    // Sets one of the system events, like the open event, with user_data for its waiters, or returns
    // UNKNOWN_EVENT_ID if it was deleted.
    SceInt32 set_system_event(SceUInt32 event, SceUInt64 user_data);
    // Set the delete event and the close event, or refuse the call on a timer that was deleted
    bool on_delete_call(SceUID deleter, SceUID process_id) override;
    bool on_close_call(SceUID closer, SceUID process_id) override;
    // Ends the waits and leaves the bits, and a timer's event stays armed.
    SceInt32 cancel(SceUInt32 *num_wait_threads);
    // Cancels the waits like cancel(), then replaces the whole pattern and the user data.
    SceInt32 cancel(SceUInt32 set_pattern, SceUInt64 user_data, SceUInt32 *num_wait_threads);
    // Sets result to the event's bit pattern, or returns UNKNOWN_EVENT_ID if it was deleted.
    SceInt32 get_pattern(SceUInt32 &result);
    SceUID get_creator_process_id() const { return creator_process_id; }
    // Fills info with what the event's info reports, or returns UNKNOWN_EVENT_ID if it was deleted.
    SceInt32 info(SceKernelEventInfo &info);

    // The steps of a multiple event wait, which take the lock, then the waiter's
    // Takes the bits for entry of wait if they match it, else queues its node while queueing.
    // Returns whether the entry finished: it got the bits, or the event was deleted.
    bool scan_multiple(MultipleEventWait &wait, SceUInt32 entry, bool queueing);
    // Takes node off the queue if it is still there, after its wait ended, and serves the others.
    void leave_multiple(WaitNode &node);
    // Moves the node of entry to its place for the thread's priority if thread still waits in wait,
    // the node is queued here and the event orders its waiters by priority. The call may be gone,
    // so wait is only compared until then.
    void requeue_multiple(ThreadState &thread, const MultipleEventWait *wait, SceUInt32 entry);

protected:
    Event(SceUInt32 attr, std::string_view name, SceUInt32 init_pattern, SceUInt64 init_user_data, SceUID creator_process_id = PROCESS_ID);

    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Takes the event if wait_pattern matches, or returns SCE_KERNEL_ERROR_EVENT_COND. The lock must be held.
    SceInt32 try_take(SceUInt32 wait_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data);
    // Returns the guest's result of a wait, and gives a wait that a delete or a cancel ended the error
    // event.
    SceInt32 wait_result(SceInt32 r, SceUInt32 *result_pattern);
    // Sets or pulses the bits with user_data and gives them to the waits they match. notify_arg is the
    // argument of the notification that follows, or null. The lock must be held.
    void fire(SceUInt32 set_pattern, SceUInt64 user_data, bool is_set, const SceInt32 *notify_arg);
    // Gives the event's bits to the waits they match, in queue order.
    void serve() override;
    // serve() for a set whose notification with notify_arg follows, or null
    void serve_bits(const SceInt32 *notify_arg);
    // Ends every wait on the event with result, and returns how many waiting threads and taken
    // multiple event entries it ended. The lock must be held.
    SceUInt32 end_all_waits(SceInt32 result);
    // Ends every event wait on the event with WAIT_CANCEL, and returns how many waiting threads and
    // taken multiple event entries it ended. A message pipe's send or receive goes on. The lock must
    // be held.
    SceUInt32 cancel_waits();
    // Ends node, an entry of a multiple event wait, with result, bits and user data, and wakes its
    // thread once the wait is done. Returns whether the wait still took the entry. The lock must be
    // held, takes the waiter's.
    bool end_node(WaitNode &node, SceInt32 result, SceUInt32 bits, SceUInt64 user_data, const SceInt32 *notify_arg);

    // Guarded by the lock
    SceUInt32 pattern;
    SceUInt64 last_user_data;
    const SceUID creator_process_id;
};

class SimpleEvent final : public WithClass<SimpleEvent, Event> {
public:
    static constexpr UidClass uid_class = UidClass::simple_event;

private:
    friend class Ref<SimpleEvent>;

    SimpleEvent(SceUInt32 attr, std::string_view name, SceUInt32 init_pattern, SceUID creator, SceUID process_id = PROCESS_ID);

public:
    // Returns the error a create with these arguments gets, or SCE_KERNEL_OK
    static SceInt32 check_create(SceUInt32 attr, SceUInt32 init_pattern, const SceKernelSimpleEventOptParam *opt);

    // Pulses bits of an event the kernel made, which aren't limited to the user defined ones, and
    // notifies the registered callbacks with notify_arg
    void pulse_and_notify(SceUInt32 pattern, SceInt32 notify_arg);
};

using SimpleEventRef = Ref<SimpleEvent>;

using EventRef = Ref<Event>;

// The CPU timer class, the parent of the timer class
class CpuTimer : public WithClass<CpuTimer, Event> {
protected:
    using WithClass::WithClass;
};

class Timer final : public WithClass<Timer, CpuTimer> {
public:
    static constexpr UidClass uid_class = UidClass::timer;

private:
    friend class Ref<Timer>;
    friend class TimerService;

    Timer(TimerService &timers, SceUInt32 attr, std::string_view name, SceUID creator, SceUID process_id = PROCESS_ID);

    // The timer's place in the service's list while it is armed
    IntrusiveLink<Timer> service_link;
    const SceUID creator_process_id;

public:
    // Returns the error for arguments a create can't use, or 0. opt_size is the option's size word, 0
    // without an option.
    static SceInt32 check_create(SceUInt32 attr, SceSize opt_size);

    // Arms a set or pulse event, replacing the one armed before.
    SceInt32 set_event(bool pulse, SceKernelSysClock interval, SceInt32 repeats);
    SceInt32 start();
    SceInt32 stop();
    // Ends the waits like Event::cancel and drops the armed event, the timer keeps counting.
    SceInt32 cancel(SceUInt32 *num_wait_threads);
    // Replaces the count and returns its old value, or the error.
    std::expected<uint64_t, SceInt32> set_time(uint64_t new_time);
    // Sets time to how much time the timer counted, or returns UNKNOWN_TIMER_ID if it was deleted.
    SceInt32 get_time(uint64_t &time) const;
    // Sets time to the clock time the count runs from, 0 while the timer is stopped, or returns
    // UNKNOWN_TIMER_ID if it was deleted.
    SceInt32 get_base(uint64_t &time) const;
    // Sets time to how much time the armed event has left, or returns EVENT_NOT_SET with no event
    // armed or UNKNOWN_TIMER_ID if it was deleted.
    SceInt32 remaining_time(uint64_t &time);
    // Fills info with what the timer's info reports, with the clock time the count runs from as the
    // base of a running timer, or returns UNKNOWN_TIMER_ID if it was deleted.
    SceInt32 timer_info(SceKernelTimerInfo &info);
    // Stops the timer, ends its use through all of its UIDs, which stay, and sets the delete event.
    // Its waits end only with its last UID. Refuses a timer that was deleted already.
    bool on_delete_call(SceUID deleter, SceUID process_id) override;

private:
    // Fires an event still due by cutoff, then rearms a repeating event.
    void expire(uint64_t cutoff);
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Returns how much time the timer counted. The lock must be held.
    uint64_t count() const;

    TimerService &timers;
    // Written with both locks held, read with either.
    uint64_t deadline = 0;

    // Guarded by the lock
    bool is_started = false;
    // An event is set, and a fired one shot event stays armed
    bool armed = false;
    bool is_repeat = false;
    bool is_pulse = false;
    // The clock time the count runs from while the timer is started, 0 if it never started
    uint64_t base = 0;
    // The count while the timer is stopped
    uint64_t stopped_count = 0;
    // The count the armed event is due at
    uint64_t schedule = 0;
    uint64_t event_interval = 0;
};

using TimerRef = Ref<Timer>;

// Armed timers and the threads of waits with a deadline, each in deadline order, which one host
// thread fires and ends.
class TimerService {
public:
    ~TimerService();
    void start();
    void stop();

    // Called with the timer lock held. The service lock comes after it.
    void arm(Timer &timer, uint64_t deadline);
    void disarm(Timer &timer);
    bool take_due(Timer &timer, uint64_t cutoff);

    // Called with the thread lock held, and the lock of the object it waits on if there is one. The
    // service lock comes after them.
    void arm(ThreadState &thread, Deadline deadline);
    // Takes the armed thread off the list and gives back its deadline
    Deadline disarm(ThreadState &thread);
    // Whether thread is still armed with a deadline at or before cutoff
    bool due(ThreadState &thread, uint64_t cutoff);

private:
    void run();
    // Takes timer off the list if it is on it, and moves the batch on if it was next
    void unlink(Timer &timer);

    std::mutex mutex;
    std::condition_variable wake;
    // The armed timers by deadline, borrowed. A delete disarms a timer before its UID goes.
    IntrusiveList<Timer, MemberLink<&Timer::service_link>> timers;
    // The next timer of the batch being fired, guarded by the lock
    decltype(timers)::iterator cursor = timers.end();
    // No batch starts before this time, set after each batch and when a timer is armed as the first
    uint64_t batch_floor = 0;
    // The threads of the waits with a deadline by deadline, borrowed. The end of a wait disarms it.
    IntrusiveList<ThreadState, MemberLink<&ThreadState::timeout_link>> waits;
    bool stopping = false;
    std::thread thread;
};

class Semaphore final : public WithClass<Semaphore, Waitable> {
public:
    static constexpr UidClass uid_class = UidClass::semaphore;

private:
    friend class Ref<Semaphore>;

    Semaphore(SceUInt32 attr, std::string_view name, SceInt32 init_val, SceInt32 max_val, MemState *address_space = nullptr, SceUID creator_thread = 0);

    const SceInt32 init_val;
    const SceInt32 max;

public:
    MemState *const address_space;
    const SceUID creator_thread;

    // Returns the error a create with these arguments gets, or SCE_KERNEL_OK
    static SceInt32 check_create(SceUInt32 attr, SceInt32 init_val, SceInt32 max_val, const SceKernelSemaOptParam *opt);
    static SceInt32 check_create_16xx(SceUInt32 attr, SceInt32 init_val, SceInt32 max_val, SceSize opt_size);

    // The caller refuses a count below 1, or below 0 for a signal, before the class lookup.
    SceInt32 wait(ThreadState &thread, SceInt32 need_count, SceUInt32 *timeout, bool callbacks);
    SceInt32 poll(ThreadState &thread, SceInt32 need_count);
    SceInt32 signal(SceInt32 count);
    SceInt32 cancel(SceInt32 set_count, SceUInt32 *num_wait_threads);
    // Fills info with what the semaphore's info reports, or returns UNKNOWN_SEMA_ID if it was deleted.
    SceInt32 info(SceKernelSemaInfo &info) const;

private:
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Takes need_count if the count covers it and no waiter is queued ahead of thread. The lock
    // must be held.
    bool try_take(ThreadState &thread, SceInt32 need_count);
    // Gives the count to the waits it covers, in queue order up to the first it doesn't.
    void serve() override;

    // Guarded by the lock
    SceInt32 val;
};

using SemaphoreRef = Ref<Semaphore>;

class Condvar;

// Picks the link of a condition variable in its mutex's list, declared before Condvar is complete
template <class T>
struct MutexLink : MemberLink<&T::mutex_link> {};

// A mutex condition variables can be bound to
class CondMutex : public Waitable {
public:
    // Lists a new condition variable on the mutex, or returns false if the mutex was deleted.
    bool add_condition(Condvar &condition);

protected:
    using Waitable::Waitable;

    // Unlocks the mutex once for a condition variable wait.
    virtual SceInt32 unlock_for_cond(ThreadState &thread) = 0;
    // Locks the mutex once again after a condition variable wait, without a timeout.
    virtual SceInt32 lock_for_cond(ThreadState &thread, bool callbacks) = 0;
    // Ends the waits on the condition variables of a deleted mutex, each with the lock let go since
    // a condition variable's lock comes first.
    void end_condition_waits(std::unique_lock<std::mutex> &guard);
    // Returns ILLEGAL_COUNT for a lock or unlock count the mutex can't take, or SCE_KERNEL_OK
    SceInt32 check_count(SceInt32 count) const;

private:
    friend class Condvar;

    // The condition variables on the mutex, borrowed, each until it or the mutex is deleted. The lock
    // guards the list also once the mutex was deleted.
    IntrusiveList<Condvar, MutexLink<Condvar>> conditions;

    // Takes a condition variable that is deleted or destroyed off the list.
    void remove_condition(Condvar &condition);
};

class Mutex : public WithClass<Mutex, CondMutex> {
public:
    static constexpr UidClass uid_class = UidClass::mutex;

    // The mutex's place in its owner's list
    IntrusiveLink<Mutex> held_link;

private:
    friend class Ref<Mutex>;

protected:
    Mutex(SceUInt32 attr, std::string_view name, SceInt32 init_count, ThreadStateRef thread, int ceiling, MemState *address_space = nullptr);

private:
    const SceInt32 init_count;

public:
    // The ceiling priority the mutex was created with, SCE_KERNEL_LOWEST_PRIORITY_KERNEL for none.
    // Its owner runs at least at it.
    const int ceiling;
    MemState *const address_space;
    const SceUID creator_thread;

    // Returns the error for arguments the caller can't use, or 0. Kernel callers may use more attributes.
    static SceInt32 check_create(SceUInt32 attr, SceInt32 init_count, const SceKernelMutexOptParam *opt, bool kernel);

    SceInt32 acquire(ThreadState &thread, SceInt32 count, SceUInt32 *timeout, bool callbacks);
    SceInt32 try_acquire(ThreadState &thread, SceInt32 count);
    SceInt32 release(ThreadState &thread, SceInt32 unlock_count);
    SceInt32 cancel(ThreadState &thread, SceInt32 new_count, SceUInt32 *num_wait_threads);
    // Gives the mutex to its next waiter if thread still owns it, for an ending thread or a mutex that isn't added.
    void release_if_owned_by(ThreadState &thread);
    // Fills info with what the mutex's info reports, or returns UNKNOWN_MUTEX_ID if it was deleted.
    SceInt32 info(SceKernelMutexInfo &info) const;

private:
    // Guarded by the lock, read by the info
    SceInt32 lock_count;
    // The thread that holds the mutex and lists it, or null. It gives the mutex back when it ends.
    ThreadState *owner = nullptr;

    // Makes thread the owner, and lists the mutex in what it holds, which raises it to a ceiling.
    // The lock must be held, except while the mutex is created.
    void set_owner(ThreadState &thread);
    // Leaves the mutex with no owner and unlists it, which drops the owner's ceiling. The lock must be
    // held. Returns the old owner if its priority changed, so that it moves in the queue it waits on
    // with take_priority_place() once no object's lock is held.
    [[nodiscard]] ThreadStateRef clear_owner();

    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    SceInt32 unlock_for_cond(ThreadState &thread) override;
    SceInt32 lock_for_cond(ThreadState &thread, bool callbacks) override;
    // Takes the mutex if it is free or owned by thread, or returns why it can't. The lock must be held.
    SceInt32 try_take(ThreadState &thread, SceInt32 count);
    // Gives a free mutex to the first waiter, if there is one.
    void serve() override;
};

using MutexRef = Ref<Mutex>;

// Words 0 and 1 of a lightweight mutex work area, the owner in the low half and the wait count in
// the high half, as one atomic.
inline std::atomic_ref<std::uint64_t> lw_owner_and_waits(SceKernelLwMutexWork &work) {
    return std::atomic_ref(*reinterpret_cast<std::uint64_t *>(&work.owner));
}

// A mutex whose owner and lock count live in its work area in guest memory
class LwMutex final : public WithClass<LwMutex, CondMutex> {
public:
    static constexpr UidClass uid_class = UidClass::lw_mutex;

private:
    friend class Ref<LwMutex>;

    LwMutex(SceUInt32 attr, std::string_view name, SceInt32 init_count, Ptr<SceKernelLwMutexWork> workarea, MemState *address_space = nullptr, SceUID creator_thread = 0);

    const SceInt32 init_count;

public:
    const Ptr<SceKernelLwMutexWork> workarea;
    MemState *const address_space;
    const SceUID creator_thread;

    // Returns the error for arguments a create can't use, or 0.
    static SceInt32 check_create(SceUInt32 attr, SceInt32 init_count, const SceKernelLwMutexOptParam *opt);

    SceInt32 lock(ThreadState &thread, SceInt32 count, SceUInt32 *timeout, bool callbacks);
    SceInt32 unlock(ThreadState &thread, SceInt32 count);
    // Fills info with what the lightweight mutex's info reports, or returns why it can't.
    SceInt32 info(const MemState &mem, SceKernelLwMutexInfo &info) const;

private:
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    SceInt32 unlock_for_cond(ThreadState &thread) override;
    SceInt32 lock_for_cond(ThreadState &thread, bool callbacks) override;
    // Adds count to the owner's lock count in copy, read from the work area, or returns why it can't.
    SceInt32 lock_again(MemState &mem, const SceKernelLwMutexWork &copy, SceInt32 count);
};

class HeavyMutex final : public WithClass<HeavyMutex, Mutex> {
public:
    static constexpr UidClass uid_class = UidClass::mutex;

private:
    friend class Ref<HeavyMutex>;

    HeavyMutex(SceUInt32 attr, std::string_view name, SceInt32 init_count, ThreadStateRef thread, int ceiling, MemState *address_space = nullptr);
};

class RWLock final : public WithClass<RWLock, Waitable> {
public:
    static constexpr UidClass uid_class = UidClass::rw_lock;

private:
    friend class Ref<RWLock>;

    RWLock(SceUInt32 attr, std::string_view name);

public:
    // The lock's place in its write owner's list
    IntrusiveLink<RWLock> held_link;

    // Returns the error a create with these arguments gets, or SCE_KERNEL_OK. opt_size is the size
    // word of the option, 0 without one.
    static SceInt32 check_create(SceUInt32 attr, SceSize opt_size);

    SceInt32 acquire(ThreadState &thread, bool is_write, SceUInt32 *timeout, bool callbacks);
    SceInt32 try_acquire(ThreadState &thread, bool is_write);
    SceInt32 release(ThreadState &thread, bool is_write);
    SceInt32 cancel(ThreadState &thread, SceUInt32 *num_read_wait_threads, SceUInt32 *num_write_wait_threads, SceInt32 flag);
    // Releases the write lock if thread, which is ending, still holds it. A read lock stays held, like on
    // a Vita.
    void release_if_write_locked_by(ThreadState &thread);
    // Fills info with what the rwlock's info reports, or returns UNKNOWN_RW_LOCK_ID if it was deleted.
    SceInt32 info(SceKernelRWLockInfo &info) const;

private:
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Takes the lock if it is free for this kind of lock, or returns why it can't. The lock must be held.
    SceInt32 try_take(ThreadState &thread, bool is_write);
    // Makes thread the writer and lists the lock in what it holds, taking thread's lock. The lock must be held.
    void set_write_owner(ThreadState &thread);
    // Leaves the lock with no writer and unlists it, taking the writer's lock. The lock must be held.
    void clear_write_owner();
    // Gives the lock to the waiters that get it next: every waiting reader while no writer holds or
    // waits for it, or else the first waiting writer once nobody holds it.
    void serve() override;

    // Guarded by the lock
    // The read locks of every reader, or the writer's count. Readers aren't tracked one by one, like
    // on a Vita, so any thread may read unlock while readers hold it.
    SceInt32 lock_count = 0;
    // The thread that holds the write lock, or null
    ThreadState *write_owner = nullptr;
};

using RWLockRef = Ref<RWLock>;

class EventFlag final : public WithClass<EventFlag, Waitable> {
public:
    static constexpr UidClass uid_class = UidClass::event_flag;

private:
    friend class Ref<EventFlag>;

    EventFlag(SceUInt32 attr, std::string_view name, SceUInt32 init_pattern);

public:
    // The flag's place in its holder's list
    IntrusiveLink<EventFlag> held_link;

private:
    // The pattern the event flag was created with, for its info
    const SceUInt32 init_pattern;

    // Returns ILLEGAL_MODE for a wait mode a poll or wait can't use, or SCE_KERNEL_OK
    static SceInt32 check_mode(SceUInt32 wait_mode);

public:
    // Returns the error a create with these arguments gets, or SCE_KERNEL_OK
    static SceInt32 check_create(SceUInt32 attr, const SceKernelEventFlagOptParam *opt);

    SceInt32 wait(ThreadState &thread, SceUInt32 pattern, SceUInt32 wait_mode, SceUInt32 *out_bits, SceUInt32 *timeout, bool callbacks);
    SceInt32 poll(SceUID thread_id, SceUInt32 pattern, SceUInt32 wait_mode, SceUInt32 *out_bits);
    SceInt32 set(SceUInt32 pattern);
    SceInt32 clear(SceUInt32 pattern);
    SceInt32 cancel(SceUInt32 pattern, SceUInt32 *num_wait_threads);
    // Fills info with what the event flag's info reports, or returns UNKNOWN_EVF_ID if it was deleted.
    SceInt32 info(SceKernelEventFlagInfo &info) const;
    // Drops the holds on the flag if thread, which is ending, still has them.
    void release_if_held_by(ThreadState &thread);

private:
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Returns whether another thread's wait holds the flag. The lock must be held.
    bool held_by_other(SceUID thread_id) const;
    // Takes the flags for the thread if pattern matches them, or returns why it can't. The lock must
    // be held.
    SceInt32 try_take(SceUID thread_id, SceUInt32 pattern, SceUInt32 wait_mode, SceUInt32 *out_bits);
    // Completes wait if the flags match its pattern: writes its out bits and clears the flags its
    // mode asks for. Returns false if they don't match. The lock must be held.
    bool take(const WaitRequest &wait);
    // Gives the flags to the waits they match, in queue order.
    void serve() override;
    // Writes the bits for every end but a callback's, unless a set did, and gives back the hold.
    void wait_ended(ThreadState &thread, SceInt32 result) override;
    // Gives back one hold of the holder for its own take. The lock must be held.
    void drop_hold();
    // Makes thread the holder and lists the flag in what it holds, taking thread's lock. The lock must be held.
    void set_holder(ThreadState &thread);
    // Leaves the flag with no holder and unlists it, taking the holder's lock. The lock must be held.
    void clear_holder();

    // Guarded by the lock
    SceUInt32 flags;
    // Without SCE_EVENT_WAITMULTIPLE, the thread whose waits hold the flag and how many waits hold
    // it. Other threads can't wait on or poll a held flag. A wait releases its hold when it gets the
    // bits, when a cancel or delete wakes it, or when it times out in the queue. A wait that ends
    // before sleeping without getting the bits, like one with a timeout of 0, keeps its hold until
    // the thread ends or the flag is deleted.
    ThreadState *holder = nullptr;
    int holds = 0;
};

using EventFlagRef = Ref<EventFlag>;

class Condvar : public Waitable {
protected:
    // Kept for the condition variable's whole life, so it can always leave the mutex's list
    const Ref<CondMutex> associated_mutex;

public:
    MemState *const address_space;
    const SceUID creator_thread;
    // The condition variable's place in its mutex's list, which it leaves when either is deleted
    IntrusiveLink<Condvar> mutex_link;

    // Returns the error for arguments a create can't use, or 0. opt_size is 0 with no option.
    static SceInt32 check_create(SceUInt32 attr, SceSize opt_size);

    SceInt32 wait(ThreadState &thread, SceUInt32 *timeout, bool callbacks);
    // Wakes the first waiter in queue order, if there is one
    SceInt32 signal_one();
    // Wakes every waiter
    SceInt32 signal_all();
    // Wakes the thread thread_id, or returns ILLEGAL_THREAD_ID if it doesn't wait on the condition
    // variable
    SceInt32 signal_to(SceUID thread_id);
    // Returns how many threads wait on the condition variable, 0 once it was deleted.
    SceUInt32 num_waiters() const;

    ~Condvar();

protected:
    // The mutex's UID, which the mutex's delete sets to -1 under the lock
    SceUID mutex_id;

    Condvar(SceUInt32 attr, std::string_view name, Ref<CondMutex> associated_mutex, MemState *address_space = nullptr, SceUID creator_thread = 0);

private:
    friend class CondMutex;

    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Ends the waits on the condition variable when its mutex is deleted.
    void end_mutex_waits();
    bool lightweight() const { return get_uid_class() == UidClass::lw_cond; }
};

class LwCond final : public WithClass<LwCond, Condvar> {
public:
    static constexpr UidClass uid_class = UidClass::lw_cond;

private:
    friend class Ref<LwCond>;

    LwCond(SceUInt32 attr, std::string_view name, Ref<LwMutex> associated_mutex, Ptr<SceKernelLwCondWork> workarea, MemState *address_space = nullptr, SceUID creator_thread = 0);

public:
    // Fills info with what the lightweight condition variable's info reports, or returns
    // UNKNOWN_LW_COND_ID if it was deleted.
    SceInt32 info(SceKernelLwCondInfo &info) const;
    const Ptr<SceKernelLwCondWork> workarea;
};

class HeavyCond final : public WithClass<HeavyCond, Condvar> {
public:
    static constexpr UidClass uid_class = UidClass::cond;

private:
    friend class Ref<HeavyCond>;

    HeavyCond(SceUInt32 attr, std::string_view name, MutexRef associated_mutex, MemState *address_space = nullptr, SceUID creator_thread = 0);

public:
    // Fills info with what the condition variable's info reports, or returns UNKNOWN_COND_ID if it was
    // deleted.
    SceInt32 info(SceKernelCondInfo &info) const;
};

using CondvarRef = Ref<Condvar>;

// One piece of a message pipe transfer, a buffer in guest memory
struct MsgPipeVector {
    Ptr<void> base;
    SceSize size;
};

// How far a message pipe send or receive got, kept in the caller's frame so that whoever moves
// bytes carries it on
struct MsgPipeTransfer {
    MemState *mem;
    // The guest list of pieces, read one piece at a time as the bytes move
    Ptr<const MsgPipeVector> vectors;
    SceUInt32 count;
    // Where the caller gets the size moved, or null
    Ptr<SceSize> size;
    SceSize total;
    SceSize left;
    bool full;
    // The piece the next byte goes to or comes from, how far into it, and the index of the next one
    MsgPipeVector current{};
    SceSize offset = 0;
    SceUInt32 next = 0;

    MsgPipeTransfer(MemState &mem, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size, SceSize total, bool full);
    // Returns whether it moved what its mode asks for
    bool done() const;
    // Returns whether it moved part of its bytes, which keeps it at the head of its queue
    bool keeps_place() const;
    // Steps over the moved and empty pieces, false when the next piece can't be read
    bool seek();
    void advance(SceSize n);
    // Writes the size moved so far for the caller, false when the word isn't all mapped
    bool report() const;
};

// A message pipe send in progress
struct MsgPipeSender : MsgPipeTransfer {
    using MsgPipeTransfer::MsgPipeTransfer;
};

// A message pipe receive in progress
struct MsgPipeReceiver : MsgPipeTransfer {
    // A DONT_REMOVE receive, which copies bytes without taking them
    bool peek;

    MsgPipeReceiver(MemState &mem, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size, SceSize total, bool full, bool peek);
};

class MsgPipe final : public WithClass<MsgPipe, Event> {
public:
    static constexpr UidClass uid_class = UidClass::msg_pipe;

private:
    friend class Ref<MsgPipe>;

    MsgPipe(SceUInt32 attr, std::string_view name, SceSize buf_size, SceUID creator_thread_id, SceUID creator_process_id = PROCESS_ID);

public:
    // Returns the error a create with these arguments gets, or SCE_KERNEL_OK. opt_size is the size
    // word of the option, 0 without one.
    static SceInt32 check_create(SceUInt32 type, SceUInt32 attr, SceSize buf_size, SceSize opt_size);

    // Both move the bytes of the pieces in order, waiting until a FULL call moved all of them or an
    // ASAP call any. The size moved so far is kept in size, which may be null, and a DONT_WAIT call
    // ends at once like a try and writes no size. The app's timeout word, which may be null, is
    // read and written in place during the wait.
    SceInt32 receive(ThreadState &thread, SceUInt32 wait_mode, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size, Ptr<SceUInt32> timeout, bool callbacks);
    SceInt32 send(ThreadState &thread, SceUInt32 wait_mode, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size, Ptr<SceUInt32> timeout, bool callbacks);
    // Both move what they can at once, without waiting
    SceInt32 try_receive(ThreadState &thread, SceUInt32 wait_mode, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size);
    SceInt32 try_send(ThreadState &thread, SceUInt32 wait_mode, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<SceSize> size);
    SceInt32 cancel(SceUInt32 *num_send_wait_threads, SceUInt32 *num_receive_wait_threads);
    // Fills info with what the message pipe's info reports, or returns UNKNOWN_MSG_PIPE_ID if it was
    // deleted.
    SceInt32 info(SceKernelMppInfo &info) const;

private:
    // Counts the bytes of the pieces in counted and returns SCE_KERNEL_OK, or the error for a piece
    // that can't be read, a piece with no buffer or pieces past the capacity, with counted up to there
    SceInt32 check_pieces(const MemState &mem, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceSize &counted) const;
    void waiter_added(ThreadState &thread) override;
    bool queues_behind_head(const ThreadState &thread) const override;
    void wait_ended(ThreadState &thread, SceInt32 result) override;
    // Sets the event bits of a call that ended with result after moving moved bytes, notifies the
    // event callbacks and returns result
    SceInt32 transfer_result(std::unique_lock<std::mutex> &guard, SceInt32 result, const MsgPipeTransfer &transfer, bool sending);
    SceInt32 transfer_result(std::unique_lock<std::mutex> &guard, SceInt32 result, SceSize moved, bool sending);
    void end_waits(SceUID deleter, std::unique_lock<std::mutex> &guard) override;
    // Carries on the waiters' transfers from the head, up to the first that doesn't end
    void serve() override;
    // Returns the first waiting sender or receiver, or null
    ThreadState *first_sender();
    ThreadState *first_receiver();
    // Moves the sender's bytes to the waiting receivers, then puts the rest into the pipe. Returns
    // INVALID_MEMORY_ACCESS when a piece of either side or the receiver's size can't be reached, with
    // the bytes before it moved and the receiver still waiting.
    SceInt32 give(MsgPipeSender &sender);
    // Moves bytes to the receiver from the pipe, then from the waiting senders, which put their rest
    // into the pipe. Returns INVALID_MEMORY_ACCESS like give(), for the sender's pieces and size.
    SceInt32 take(MsgPipeReceiver &receiver);
    // Copies n bytes from the sender's pieces into the ring, and moves the sender on if commit. A
    // piece is copied all or nothing, and false means one couldn't be read.
    bool copy_pieces_to_ring(MsgPipeSender &sender, SceSize n, bool commit);
    // Copies n bytes from the ring into the receiver's pieces. False means one couldn't be written,
    // with its mapped part written and its bytes left in the ring.
    bool copy_ring_to_pieces(MsgPipeReceiver &receiver, SceSize n);
    // Puts as much of the sender's rest into the pipe as its mode allows, false like
    // copy_pieces_to_ring()
    bool fill(MsgPipeSender &sender);
    // Returns the bytes a receive can get at once, the pipe's and those the waiting senders still have
    SceSize available() const;
    // Returns whether a new call with request goes ahead of the calls already waiting on its side
    bool goes_first(const WaitRequest &request, int priority);

    // Guarded by the lock. The ring of capacity bytes holds held bytes from read_pos, and a send
    // writes at write_pos.
    SceSize capacity;
    std::unique_ptr<std::byte[]> buffer;
    SceSize write_pos = 0;
    SceSize read_pos = 0;
    SceSize held = 0;
    // Senders and receivers wait in the one queue
    enum class Side {
        none,
        senders,
        receivers,
    };
    Side waiting_side = Side::none;
    SceUInt32 side_count = 0;
    bool head_partial = false;
};

using MsgPipeRef = Ref<MsgPipe>;

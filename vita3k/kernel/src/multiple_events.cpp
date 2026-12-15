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

#include <kernel/multiple_events.h>

#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>

namespace {
template <std::size_t... I>
std::array<WaitNode, sizeof...(I)> make_nodes(ThreadState &thread, MultipleEventWait &wait, std::index_sequence<I...>) {
    return { WaitNode(thread, wait, I)... };
}
} // namespace

MultipleEventWait::MultipleEventWait(ThreadState &thread, bool or_mode, SceUInt32 count, bool takes_results)
    : thread(thread)
    , or_mode(or_mode)
    , count(count)
    , results(takes_results ? result_array.data() : nullptr)
    , nodes(make_nodes(thread, *this, std::make_index_sequence<SCE_KERNEL_MULTIPLE_EVENTS_MAX>())) {}

bool MultipleEventWait::is_finished(SceUInt32 entry) const {
    return finished.test(entry);
}

void MultipleEventWait::finish(SceUInt32 entry, SceInt32 result, SceUInt32 bits, SceUInt64 user_data) {
    if (results) {
        SceKernelResultEvent &out = results[written++];
        out.eventId = list[entry].eventId;
        out.result = result;
        out.resultPattern = bits;
        out.userData = user_data;
    }
    finished.set(entry);
}

void MultipleEventWait::clean_up() {
    for (SceUInt32 i = 0; i < count; ++i) {
        EventRef event;
        {
            const std::lock_guard<std::mutex> lock(thread.thread_mutex);
            event = std::move(events[i]);
        }
        // The event's lock orders this with a walk that ends the node, a delete's too
        if (event)
            event->leave_multiple(nodes[i]);
    }
    const std::lock_guard<std::mutex> lock(thread.thread_mutex);
    scanning = false;
}

bool MultipleEventWait::takes_results() const {
    return scanning || (thread.status == ThreadStatus::waiting && thread.wait_state.target.id == SCE_KERNEL_MULTIPLE_EVENTS_WAIT_ID);
}

SceInt32 MultipleEventWait::run(KernelState &kernel, SceUInt32 *timeout, bool callbacks) {
    const SceInt32 result = run_passes(kernel, timeout, callbacks);
    const std::lock_guard<std::mutex> lock(thread.thread_mutex);
    thread.wait_state.request = {};
    return result;
}

SceInt32 MultipleEventWait::run_passes(KernelState &kernel, SceUInt32 *timeout, bool callbacks) {
    // One deadline for every pass
    const Deadline deadline = deadline_from(timeout);
    SceInt32 result;
    do {
        // A pending callback runs before any event is looked up
        if (callbacks && thread.has_pending_callbacks()) {
            if (const SceInt32 r = thread.run_callbacks())
                return r;
        }
        // The walks find the call in the thread's request, which a wait in a callback replaces
        {
            const std::lock_guard<std::mutex> lock(thread.thread_mutex);
            scanning = true;
            thread.wait_state.request = { .multiple = this };
        }
        // In OR mode an entry that finishes stops the queueing, and the scan still takes the others
        bool queueing = true;
        for (SceUInt32 i = 0; i < count; ++i) {
            {
                const std::lock_guard<std::mutex> lock(thread.thread_mutex);
                if (is_finished(i))
                    continue;
            }
            const EventRef event = kernel.objects.find<Event>(list[i].eventId);
            bool done;
            if (event) {
                done = event->scan_multiple(*this, i, queueing);
            } else {
                const std::lock_guard<std::mutex> lock(thread.thread_mutex);
                finish(i, SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID, SCE_KERNEL_EVENT_ERROR, 0);
                done = true;
            }
            if (done && or_mode)
                queueing = false;
        }

        std::unique_lock<std::mutex> lock(thread.thread_mutex);
        if (thread.exiting()) {
            lock.unlock();
            clean_up();
            return SCE_KERNEL_ERROR_THREAD_STOPPED;
        }
        // Every entry finished, or there is none
        if (queued == 0) {
            lock.unlock();
            clean_up();
            return SCE_KERNEL_OK;
        }
        // An entry finished in OR mode
        if (or_mode && queued != count) {
            lock.unlock();
            clean_up();
            return SCE_KERNEL_OK;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            lock.unlock();
            clean_up();
            if (timeout)
                *timeout = 0;
            return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
        }
        // The thread waits on no queue, its entries' nodes are in their events' queues
        thread.wait_state.time_left = deadline == Deadline::max() ? nullptr : timeout;
        thread.wait_state.deadline = deadline;
        thread.wait_state.object = nullptr;
        scanning = false;
        thread.enter_wait({ wait_type(SCE_KERNEL_WAITTYPE_MP_EVENTS, callbacks), SCE_KERNEL_MULTIPLE_EVENTS_WAIT_ID });
        result = thread.sleep(lock, deadline);
        lock.unlock();
        clean_up();
        // A notify ends the sleep, and the next pass runs the callbacks
    } while (result == SCE_KERNEL_ERROR_NOTIFY_CALLBACK && callbacks);

    // The loop only ends after a sleep, and only a sleep runs the callbacks pending at the end
    if (callbacks && thread.has_pending_callbacks()) {
        if (const SceInt32 r = thread.run_callbacks(); r < 0)
            result = r;
    }
    return result;
}

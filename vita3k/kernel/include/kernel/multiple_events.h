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

#include <kernel/sync_primitives.h>
#include <kernel/thread/wait.h>
#include <kernel/types.h>

#include <array>
#include <bitset>
#include <utility>

struct KernelState;

// One sceKernelWaitMultipleEvents call, on the waiting thread's host stack. Each entry has one node,
// which the entry's event queues while the entry waits.
struct MultipleEventWait {
    MultipleEventWait(ThreadState &thread, bool or_mode, SceUInt32 count, bool takes_results);

    ThreadState &thread;
    // Any of the entries ends the wait, else all of them
    const bool or_mode;
    const SceUInt32 count;
    // The entries, with the UIDs the call looks up
    std::array<SceKernelWaitEvent, SCE_KERNEL_MULTIPLE_EVENTS_MAX> list{};
    // The results in the order the entries finished, or null if the call takes none
    std::array<SceKernelResultEvent, SCE_KERNEL_MULTIPLE_EVENTS_MAX> result_array{};
    SceKernelResultEvent *const results;
    std::array<WaitNode, SCE_KERNEL_MULTIPLE_EVENTS_MAX> nodes;
    // Only the waiting thread uses this. Entries that already queued may survive a timer's deletion.
    std::bitset<SCE_KERNEL_MULTIPLE_EVENTS_MAX> previously_queued;

    // Guarded by the thread's lock
    // The event each node was queued in, which keeps the event while the node may be in its queue
    std::array<EventRef, SCE_KERNEL_MULTIPLE_EVENTS_MAX> events;
    // The nodes queued now
    SceUInt32 queued = 0;
    // The results written
    SceUInt32 written = 0;
    // The thread goes through the entries, from the start of each pass until it sleeps or cleans up
    bool scanning = false;
    // Bit i is set once entry i finished
    std::bitset<SCE_KERNEL_MULTIPLE_EVENTS_MAX> finished;

    // Returns whether entry finished. The thread's lock must be held.
    bool is_finished(SceUInt32 entry) const;
    // Writes the result of entry if the call takes results and marks it finished. The thread's lock
    // must be held.
    void finish(SceUInt32 entry, SceInt32 result, SceUInt32 bits, SceUInt64 user_data);
    // Returns whether the call still takes the results of its entries: it scans them or sleeps on
    // them. The thread's lock must be held.
    bool takes_results() const;

    // Runs the call: each pass runs the pending callbacks, goes through the entries, then sleeps
    // until an entry or all of them end. Returns the error, or 0.
    SceInt32 run(KernelState &kernel, SceUInt32 *timeout, bool callbacks);

private:
    // The passes of run()
    SceInt32 run_passes(KernelState &kernel, SceUInt32 *timeout, bool callbacks);
    // Takes every node still queued off its event, which serves the others
    void clean_up();
};

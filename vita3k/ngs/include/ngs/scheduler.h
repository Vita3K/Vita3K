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

#include <util/types.h>

#include <mem/ptr.h>

#include <condition_variable>
#include <queue>
#include <vector>

struct MemState;
struct KernelState;

struct SceNgsPatchSetupInfo;

namespace ngs {
struct Voice;
struct Patch;
struct Rack;
struct System;
struct State;

enum class PendingType {
    ReleaseRack
    // TODO add voice operations during system lock
};

struct OperationPending {
    PendingType type;
    System *system;
    union {
        // ReleaseRack
        struct {
            State *state;
            Rack *rack;
            // can't use a ptr, otherwise the default constructor is deleted
            Address callback;
        } release_data;
    };
};

struct VoiceScheduler {
    std::vector<Voice *> queue;
    std::queue<OperationPending> operations_pending;

    std::recursive_mutex mutex;
    std::condition_variable_any condvar;
    bool is_updating = false;

protected:
    void deque_insert(const MemState &mem, Voice *voice);

    bool resort_to_respect_dependencies(const MemState &mem, Voice *source);

    std::int32_t get_position(Voice *v);

public:
    bool deque_voice(Voice *voice);

    bool play(const MemState &mem, Voice *voice);
    bool pause(const MemState &mem, Voice *voice);
    bool resume(const MemState &mem, Voice *voice);
    bool stop(const MemState &mem, Voice *voice);
    bool off(const MemState &mem, Voice *voice);

    /**
     * @brief Put an already-active voice back into the processing queue.
     *
     * Used when a title calls sceNgsVoicePlay on a voice that is running but has fallen out of the
     * queue. Goes through deque_insert so patch dependency order is preserved; appending directly
     * would schedule the voice ahead of the voices it consumes. Returns false if the voice is not
     * active, is paused, or is already queued.
     */
    bool requeue_active(const MemState &mem, Voice *voice);

    void update(KernelState &kern, const MemState &mem, const SceUID thread_id);

    Ptr<Patch> patch(const MemState &mem, SceNgsPatchSetupInfo *info);
};

/**
 * @brief Host-side state for one System: its rack list and its scheduler.
 *
 * Lives here rather than in ngs.cpp because two things need it: the tables in ngs.cpp that own it,
 * and the NGS exports that have to keep it alive across a call (System::host_state()). Defining it
 * in the header keeps a single type rather than one visible to the implementation and a different
 * one in the forward declaration.
 *
 * It cannot be a member of System itself: System is constructed with placement new inside guest
 * memory, where a std::vector member would be overwritten by the guest.
 *
 * LIFETIME GATE. Keeping this object alive does not keep the guest System/Rack/Voice alive: teardown
 * runs their destructors, and a thread that was blocked on `scheduler.mutex` would otherwise wake up
 * holding a valid mutex for objects that no longer exist. `closing` is the gate that closes that
 * window -- teardown sets it under the same mutex before destroying anything, and every waiter
 * re-checks it after acquiring the lock (see NgsVoiceAccess).
 */
struct SystemHostState {
    std::vector<Rack *> racks;
    VoiceScheduler scheduler;

    /**
     * @brief Set under the scheduler mutex once teardown has begun for this system.
     *
     * A waiter that acquires the mutex after this is set must abandon its call instead of touching
     * the guest objects, because they are being (or already are) destroyed.
     */
    bool closing = false;

    /**
     * @brief Identifies this registration of the host state.
     *
     * system_states is keyed by the system's host address. Without a stamp, a system destroyed and
     * another created at the same address would be indistinguishable to a caller holding the old
     * handle, and it would silently operate on the new system. A ticket carrying this value is
     * rejected once the address has been reused.
     */
    uint32_t generation = 0;
};

} // namespace ngs

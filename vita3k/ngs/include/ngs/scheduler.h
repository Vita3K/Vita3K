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
#include <deque>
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
            /// Registration stamp captured when the release was queued.
            ///
            /// Two callback-based releases for the same rack can both be queued during one update;
            /// without this the scheduler destroys the rack for the first entry and then hands the
            /// same dead rack to release_rack for the second. The stamp is re-checked before the
            /// queued operation touches the rack, and duplicates for one stamp are dropped.
            uint32_t rack_generation;
            // can't use a ptr, otherwise the default constructor is deleted
            Address callback;
        } release_data;
    };
};

struct VoiceScheduler {
    std::vector<Voice *> queue;
    /// Deque rather than queue so a caller can look for an entry it is about to duplicate.
    std::deque<OperationPending> operations_pending;

    std::recursive_mutex mutex;
    std::condition_variable_any condvar;
    bool is_updating = false;

    /**
     * @brief Set under `mutex` once teardown has begun for this system.
     *
     * A caller that acquires `mutex` after this is set must abandon its call instead of touching the
     * guest objects, because they are being (or already are) destroyed.
     *
     * Lives here rather than on SystemHostState so that every read and write of it is demonstrably
     * under `mutex`: an export that checked it before locking was racing with the teardown write, and
     * a check-then-use across a lock acquisition is a window no atomic would close either.
     */
    bool closing = false;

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

    /**
     * @brief Cancel a release a reset has overtaken, so the next Play starts a normal playback.
     *
     * sceNgsVoiceInit(BASE) and sceNgsVoiceInit(ALL) put a FINALIZING voice back to AVAILABLE without
     * touching the release that off() started. Two leftovers then survive into the next playback:
     * is_releasing stays set, so the envelope takes the release branch on the very first block and fades
     * the new playback out; and a paused voice that off() re-inserted stays in the queue, where the next
     * pass can still run it against a rack the reset has already cleared.
     *
     * Called by the export under this same mutex, before it rewrites the state, because that rewrite is
     * what makes stop() refuse the voice. Keeping it here leaves the flags, the queue and the state
     * transition in the one place that owns them.
     *
     * Only FINALIZING is acted on. A voice that is merely paused, or that is ACTIVE, is left exactly as
     * it was: the export already refuses ACTIVE outright, and an init that does not reset the playback
     * state must not disturb a pause.
     *
     * Returns true when a pending release was cancelled.
     */
    bool cancel_pending_release(const MemState &mem, Voice *voice);

    /// Outcome of one scheduler pass.
    enum class UpdateResult {
        Ok, ///< the pass ran
        Closing, ///< teardown has begun; nothing was processed
        Busy, ///< another pass is in progress (a guest callback is running); nothing was processed
    };

    /**
     * @brief Run one scheduler pass.
     *
     * Busy is possible because a pass drops the mutex to run a voice's finished callback, and that
     * callback can call back into this export. Accepting the nested pass would let it finish and clear
     * is_updating while the outer pass still holds its voice snapshot, after which a release could
     * destroy those voices underneath it.
     */
    UpdateResult update(KernelState &kern, const MemState &mem, const SceUID thread_id);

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

    // Deliberately no generation stamp here.
    //
    // A stamp can only reject a stale handle if the holder carries the value it was issued for. The
    // guest holds a bare System* returned by sceNgsSystemInit and passes it back unchanged, so there is
    // nowhere for a ticket to live: after the address is reused, the old pointer and the new one are
    // the same number and no comparison can tell them apart. The voice and rack registries do stamp
    // their entries, but they are keyed by handles the host resolves itself, which is the difference.
    //
    // What actually protects a released system is VoiceScheduler::closing plus host_state() being
    // acquire-only: a released system's entry is gone from system_states, so a later call finds
    // nothing and refuses.
};

} // namespace ngs

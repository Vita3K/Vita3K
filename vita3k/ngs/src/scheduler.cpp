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

#include <ngs/scheduler.h>
#include <ngs/system.h>

#include <kernel/state.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <util/log.h>
#include <util/vector_utils.h>

namespace ngs {

bool VoiceScheduler::deque_voice(Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);

    return vector_utils::erase_first(queue, voice);
}

void VoiceScheduler::deque_insert(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);

    // Never queue the same voice twice.
    //
    // A voice keeps its queue entry while it is releasing. sceNgsVoiceInit resets the voice but does
    // not take that entry back, so the sceNgsVoicePlay that follows inserted it a second time. The
    // queue then held two entries for one voice, and release_rack removed only the first before
    // destroying the voice -- the next update walked into the remaining one. requeue_active has
    // always refused duplicates; the two callers that reach here directly (play, resume, and the
    // key-off path in off()) did not go through it.
    if (std::ranges::find(queue, voice) != queue.end())
        return;

    int32_t lowest_dest_pos = queue.size();

    // Check its dependencies position
    // [vita3k-ngs] the routing table is host-side now, keyed by the guest voice address
    auto *table = voice->rack ? voice->rack->find_patch_table(voice) : nullptr;
    if (table) {
        for (auto &patches : *table) {
            for (const auto patch : patches) {
                if (!patch) {
                    continue;
                }

                // A retired patch keeps dest/source in its record but marks its slot inactive, and
                // this walk used to order the queue by that leftover address. A destination that goes
                // away leaves the retired patch pointing at where it used to be, so a new voice placed
                // at the same address inherits an ordering constraint from a route that no longer
                // exists -- the insert then lands the voice before a neighbour it has no relationship
                // with, and a mixer can run before its source has produced this block.
                // resort_to_respect_dependencies already skips these; this path did not, which is why
                // the insert-time ordering was the only place the stale address still mattered.
                //
                // is_active() is output_sub_index != -1, and teardown clears that to -1 while
                // deliberately keeping the allocation reusable, so skipping here costs nothing.
                if (!patch.get(mem)->is_active()) {
                    continue;
                }

                Voice *dest = patch.get(mem)->dest.get(mem);
                if (!dest) {
                    continue;
                }
                const int32_t pos = get_position(dest);

                if (pos == -1) {
                    continue;
                }

                lowest_dest_pos = std::min<int32_t>(lowest_dest_pos, pos);
            }
        }
    }

    queue.insert(queue.begin() + lowest_dest_pos, voice);
}

bool VoiceScheduler::play(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_AVAILABLE) {
        return false;
    }

    // Transition
    voice->transition(mem, VOICE_STATE_ACTIVE);

    // Should Enqueue
    if (!voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::pause(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (!voice->is_paused) {
        voice->is_paused = true;

        // Remove from the list, a keyed off voice stays so that the next update ends it
        if (voice->state == VOICE_STATE_ACTIVE)
            deque_voice(voice);
        return true;
    }

    return false;
}

bool VoiceScheduler::resume(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (!voice->is_paused) {
        return false;
    }

    voice->is_paused = false;

    if (voice->state == VOICE_STATE_ACTIVE)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::requeue_active(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE)
        return false;
    if (voice->is_paused)
        return false;
    if (std::ranges::find(queue, voice) != queue.end())
        return false;

    // deque_insert places the voice before the destinations it feeds, so a resumed voice cannot
    // jump ahead of its dependencies.
    deque_insert(mem, voice);
    return true;
}

bool VoiceScheduler::cancel_pending_release(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    // Only a release still in flight can be cancelled. AVAILABLE means there is nothing to cancel, and
    // ACTIVE is refused by the export before it gets here, so acting on either would be a surprise.
    if (voice->state != VOICE_STATE_FINALIZING)
        return false;

    // Mirror stop() without going through it: stop() insists on ACTIVE or FINALIZING, and the export is
    // about to write AVAILABLE itself, so calling it here would work only by accident of ordering.
    voice->is_keyed_off = false;
    voice->is_releasing = false;
    // A paused voice that off() put back must leave again. Play ends at a state check, not at a queue
    // check, so a stale entry here would be run against a rack the reset is in the middle of clearing.
    // deque_voice is safe to call on a voice that is not queued.
    deque_voice(voice);
    voice->is_paused = false;
    return true;
}

bool VoiceScheduler::stop(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
        return false;

    voice->is_keyed_off = false;
    voice->is_releasing = false;
    voice->transition(mem, VOICE_STATE_AVAILABLE);
    deque_voice(voice);

    voice->is_paused = false;

    return true;
}

bool VoiceScheduler::off(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE)
        return false;

    voice->is_keyed_off = true;

    // Start the envelope release instead of cutting the voice off at the next update.
    //
    // FINALIZING stays because that is what the API reports as SCE_NGS_VOICE_STATE_FINALIZE; what
    // changes is that update() keeps running the module chain while is_releasing is set, so an envelope
    // with a nonzero uReleaseMsecs gets to ramp down. A chain with no envelope -- or a bypassed one --
    // never clears the flag, and update() falls back to stopping the voice on its first pass, which is
    // the behaviour before this change.
    voice->is_releasing = true;
    voice->transition(mem, VOICE_STATE_FINALIZING);
    if (voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

VoiceScheduler::UpdateResult VoiceScheduler::update(KernelState &kern, const MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);

    // Refuse once teardown has begun.
    //
    // This is the only place the check can be honest: `closing` is written under this same mutex by
    // sceNgsSystemRelease, so reading it before acquiring the lock would be a data race, and checking
    // before locking and then locking anyway leaves the window the caller thought it had closed. The
    // acquisition here is also the one the callback path releases, so keeping the check inside it does
    // not bring back the deadlock that holding an outer lock caused.
    if (closing)
        return UpdateResult::Closing;

    // Refuse a pass started from inside a running pass.
    //
    // The outer pass drops this mutex (recursively, so a same-thread re-entry would otherwise be
    // granted) while it runs a voice's finished callback. That callback can deregister the system and
    // call sceNgsSystemUpdate again; accepting the nested pass lets it complete and set is_updating to
    // false while the outer pass still holds its queue_copy and per-voice locks. A release arriving
    // afterwards then destroys those voices underneath the outer pass. The retained shared_ptr keeps
    // the mutex alive, not the voices.
    if (is_updating)
        return UpdateResult::Busy;

    is_updating = true;

    // make a copy of the queue, this way we have no issue if it is modified in a callback
    std::vector<ngs::Voice *> queue_copy = queue;

    // Do a first routine to clear inputs from previous update session
    for (ngs::Voice *voice : queue_copy) {
        voice->inputs.reset_inputs();
    }

    for (ngs::Voice *voice : queue_copy) {
        // Modify the state, in peace....
        //
        // The shared_ptr keeps the mutex alive across the unlock/lock pair further down, where the
        // guest's finished callback runs with this voice unlocked. Holding only a reference would
        // leave no owner once Voice::mutex() returned.
        //
        // Kept as a plain unique_lock rather than VoiceLock because Module::process takes a
        // std::unique_lock<std::mutex>& by reference; wrapping it would mean changing every module's
        // process() signature for no behavioural gain.
        const std::shared_ptr<std::mutex> voice_mutex_owner = voice->mutex();
        std::unique_lock<std::mutex> voice_lock(*voice_mutex_owner);

        // A callback in an earlier iteration can release this voice before this iteration reaches it.
        // sceNgsVoiceInit takes it out of the queue and clears is_paused, but queue_copy still holds
        // the pointer, so the loop used to go on and deliver a block for a voice the guest had already
        // handed back -- on whatever samples the reset left behind.
        //
        // Asked under the voice lock because the release happened there. A voice that a later Play
        // restarted is ACTIVE again and must still run, so only the states that cannot produce output
        // any more are skipped.
        if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
            continue;

        memset(voice->products, 0, sizeof(voice->products));

        // Whether this voice was already finishing when the pass started.
        //
        // Decided from the entry state, not from a module's return value: a player can publish a
        // partial block and report completion on the same call, and the modules downstream of it still
        // have to see that block. Stopping the walk early skipped the envelope on exactly that last
        // block, so a voice the envelope had muted was audible again for one block at the end.
        const bool entered_finalizing = voice->state == VOICE_STATE_FINALIZING && !voice->is_releasing;
        bool finished = entered_finalizing;
        uint32_t finished_module = 0;

        // A module that owns the release is present and active.
        //
        // This is what decides whether a still-ramping release is left queued: an envelope midway
        // through its ramp returns false and keeps Voice::is_releasing set, which is indistinguishable
        // from "nobody here handles releases" unless the module says so up front.
        bool release_owned = false;

        // The walk is gated on the *entry* state, not on whether a module has already reported
        // completion: stopping at the first true skipped the modules downstream of it on exactly the
        // block where a player publishes its last partial output and reports completion in the same
        // call, so a voice the envelope had muted was audible for one more block. A voice that was
        // already finishing when the pass started still runs nothing, as before.
        for (size_t i = 0; !entered_finalizing && i < voice->rack->modules.size(); i++) {
            if (!voice->rack->modules[i])
                continue;

            // Two separate questions, both required. owns_release() says the module type implements a
            // release ramp; can_handle_release() says this pass can actually advance it. Only the
            // first used to be asked, so a bypassed envelope -- or one with no input product to work
            // on -- counted as the owner while returning early on every block, and the voice stayed in
            // FINALIZING for ever with nothing able to clear is_releasing.
            if (voice->rack->modules[i]->owns_release() && !voice->datas()[i].is_bypassed
                && voice->rack->modules[i]->can_handle_release(mem, voice->datas()[i])) {
                release_owned = true;
            }

            if (voice->rack->modules[i]->process(kern, mem, thread_id, voice->datas()[i], scheduler_lock, voice_lock)) {
                finished = true;
                finished_module = voice->rack->modules[i]->module_id();
            }
        }

        // A chain with no *usable* release owner would sit in FINALIZING for ever, so the voice is
        // stopped here. One pass through the chain has been spent by then, which is the pre-release
        // behaviour. "Usable" is the point: an owner that cannot run this pass is no better than no
        // owner at all, and waiting for it leaks the voice.
        //
        // The loop above is skipped entirely once the voice has entered FINALIZING, so the question has
        // to be asked again here. It is not asked on the entered_finalizing path for a reason: there the
        // chain is deliberately not run at all, so no module could have advanced the ramp even if it
        // wanted to, and stopping immediately is the pre-existing behaviour. Leaving release_owned
        // false on that path is what selects it.

        // Whether this block may be heard. Decided here, once, before any cleanup below can move the
        // flags it depends on.
        //
        // Two things can silence it. A paused voice never routes its output, but stop() further down
        // clears is_paused and the delivery guard used to read it after that point -- so a paused SAS
        // voice whose short release finished inside this very update got its final block delivered, on
        // samples it had produced before the gain reached zero.
        //
        // The fallback directly above is the second case. It ends a key-off itself because no module
        // could advance the ramp, and what the chain published on the way through is not a release tail
        // but ordinary output from a voice that is being abandoned mid-route. The merge base skipped
        // module processing entirely for a voice already in FINALIZING and delivered nothing, so
        // routing that block would be a regression against it.
        //
        // The chain itself must still run in both cases: the envelope needs products[0].data to advance
        // the ramp, and the finished callback has to fire. Only delivery is suppressed.
        //
        // The third is an abandoned release, and it is decided without asking whether the chain
        // already reported completion. A player can publish its last partial block and report
        // completion on the same call, so `finished` being true says nothing about whether anything
        // advanced the ramp. Gating the mute on it let an unpaused voice with a bypassed envelope
        // deliver ordinary PCM after key-off. What separates this case from normal playback is
        // `release_owned`, not `finished`: a voice still ACTIVE when its player completes is not in
        // FINALIZING at all, and a release an envelope can advance leaves release_owned true.
        bool block_is_muted = voice->is_paused;
        if (voice->state == VOICE_STATE_FINALIZING && voice->is_releasing && !release_owned) {
            voice->is_releasing = false;
            finished = true;
            // Nothing advanced the release, so anything this pass published is unrelated to it.
            block_is_muted = true;
        }

        if (finished) {
            voice->is_keyed_off = true;
            voice->transition(mem, VOICE_STATE_FINALIZING);
            if (voice->finished_callback) {
                voice_lock.unlock();
                scheduler_lock.unlock();
                voice->invoke_callback(kern, mem, thread_id, voice->finished_callback, voice->finished_callback_user_data, finished_module);
                scheduler_lock.lock();
                voice_lock.lock();
            }
            voice->is_keyed_off = false;

            stop(mem, voice);
        }

        // Delivery is suppressed, not the chain.
        //
        // block_is_muted was decided before the cleanup above, for the reasons given there. What is left
        // to explain is why the chain ran at all: skipping it is not an option, because the envelope
        // refuses to run without products[0].data, so nothing would advance the ramp and the voice would
        // never reach its finished callback. Running the chain and discarding the products keeps both
        // properties -- the release still progresses, and nothing is mixed.
        if (!block_is_muted) {
            for (size_t i = 0; i < voice->rack->vdef->output_count; i++) {
                if (voice->products[i].data) {
                    deliver_data(mem, queue_copy, voice, static_cast<uint8_t>(i), voice->products[i]);
                }
            }
        }

        voice->frame_count++;
    }

    while (!operations_pending.empty()) {
        OperationPending &op = operations_pending.front();

        switch (op.type) {
        case PendingType::ReleaseRack: {
            // Re-check the registration stamp before touching the rack.
            //
            // Two callback-based releases for one rack can both be queued during a single update; the
            // first destroys the rack, and without this the second would hand that dead pointer
            // straight to release_rack and run its guest callback as if it had succeeded.
            const bool live = Rack::still_live(op.release_data.rack, op.release_data.rack_generation);
            if (live)
                release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
            // run callback (we know it is defined)
            kern.get_thread(thread_id)->call_guest(op.release_data.callback, { Ptr<void>(op.release_data.rack, mem).address() });
            break;
        }
        }

        operations_pending.pop_front();
    }

    is_updating = false;
    condvar.notify_all();
    return UpdateResult::Ok;
}

int32_t VoiceScheduler::get_position(Voice *v) {
    // we assume the scheduler lock is being held when calling this function
    return vector_utils::find_index(queue, v);
}

bool VoiceScheduler::resort_to_respect_dependencies(const MemState &mem, Voice *source) {
    // this function is called by patch, which already acquired the scheduler mutex

    // Get my position
    int32_t position = get_position(source);

    if (position == -1) {
        return false;
    }

    // Check all dependencies, could be optimized- @sunho suggested dfs topological sort
    auto *dep_table = source->rack ? source->rack->find_patch_table(source) : nullptr;
    if (dep_table) {
        for (size_t i = 0; i < dep_table->size(); i++) {
            for (const auto &patch : (*dep_table)[i]) {
                if (!patch || !patch.get(mem)->is_active()) {
                    continue;
                }

                Voice *dest = patch.get(mem)->dest.get(mem);
                if (!dest) {
                    continue;
                }
                const int32_t dest_pos = get_position(dest);

                if (dest_pos == -1) {
                    // Maybe not scheduled yet. Continue
                    continue;
                }

                if (dest_pos < position) {
                    // Switch to the end. Resort dependencies for this one that just got sorted too.
                    std::rotate(queue.begin() + dest_pos, queue.begin() + dest_pos + 1, queue.end());
                    resort_to_respect_dependencies(mem, dest);
                    position = get_position(source);
                }
            }
        }
    }

    return true;
}

Ptr<Patch> VoiceScheduler::patch(const MemState &mem, SceNgsPatchSetupInfo *info) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    // First, check if these two voices are scheduled yet
    Voice *source = info->source.get(mem);
    Voice *dest = info->dest.get(mem);

    Ptr<Patch> patch = source->patch(mem, info->source_output_index, info->source_output_subindex, info->dest_input_index, info->source, info->dest);

    if (!patch) {
        return patch;
    }

    const int32_t source_pos = get_position(source);
    const int32_t dest_pos = get_position(dest);

    if (source_pos == -1 || dest_pos == -1) {
        // Later
        return patch;
    }

    resort_to_respect_dependencies(mem, source);
    return patch;
}
} // namespace ngs

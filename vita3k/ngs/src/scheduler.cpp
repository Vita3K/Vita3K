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
    int32_t lowest_dest_pos = queue.size();

    // Check its dependencies position
    // [vita3k-ngs] the routing table is host-side now, keyed by the guest voice address
    auto *table = voice->rack ? voice->rack->find_patch_table(Ptr<Voice>(voice, mem), mem) : nullptr;
    if (table) {
        for (auto &patches : *table) {
            for (const auto patch : patches) {
                if (!patch) {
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

bool VoiceScheduler::update(KernelState &kern, const MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);

    // Refuse once teardown has begun.
    //
    // This is the only place the check can be honest: `closing` is written under this same mutex by
    // sceNgsSystemRelease, so reading it before acquiring the lock would be a data race, and checking
    // before locking and then locking anyway leaves the window the caller thought it had closed. The
    // acquisition here is also the one the callback path releases, so keeping the check inside it does
    // not bring back the deadlock that holding an outer lock caused.
    if (closing)
        return false;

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
        memset(voice->products, 0, sizeof(voice->products));

        // A voice that is finishing normally stops running modules immediately. One that is releasing
        // keeps going: the envelope needs to keep scaling the audio down, and reports completion by
        // returning true.
        bool finished = voice->state == VOICE_STATE_FINALIZING && !voice->is_releasing;
        uint32_t finished_module = 0;

        for (size_t i = 0; !finished && i < voice->rack->modules.size(); i++) {
            if (voice->rack->modules[i]) {
                if (voice->rack->modules[i]->process(kern, mem, thread_id, voice->datas()[i], scheduler_lock, voice_lock)) {
                    finished = true;
                    finished_module = voice->rack->modules[i]->module_id();
                }
            }
        }

        // The envelope clears is_releasing when its ramp reaches zero; the loop above then sees it
        // return true and the voice stops below. If nothing cleared it -- no envelope module in the
        // chain, or the module is bypassed -- the voice would otherwise sit in FINALIZING for ever, so
        // it is stopped here instead. One pass through the chain has been spent by then, which is the
        // pre-release behaviour.
        if (voice->state == VOICE_STATE_FINALIZING && voice->is_releasing && !finished) {
            voice->is_releasing = false;
            finished = true;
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

        for (size_t i = 0; i < voice->rack->vdef->output_count; i++) {
            if (voice->products[i].data) {
                deliver_data(mem, queue_copy, voice, static_cast<uint8_t>(i), voice->products[i]);
            }
        }

        voice->frame_count++;
    }

    while (!operations_pending.empty()) {
        OperationPending &op = operations_pending.front();

        switch (op.type) {
        case PendingType::ReleaseRack:
            release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
            // run callback (we know it is defined)
            kern.get_thread(thread_id)->call_guest(op.release_data.callback, { Ptr<void>(op.release_data.rack, mem).address() });
            break;
        }

        operations_pending.pop();
    }

    is_updating = false;
    condvar.notify_all();
    return true;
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
    auto *dep_table = source->rack ? source->rack->find_patch_table(Ptr<Voice>(source, mem), mem) : nullptr;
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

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
    auto table = voice->rack ? voice->rack->patch_table_for(Ptr<Voice>(voice, mem), mem) : nullptr;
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

bool VoiceScheduler::stop(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
        return false;

    voice->is_keyed_off = false;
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
    voice->transition(mem, VOICE_STATE_FINALIZING);
    if (voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

void VoiceScheduler::update(KernelState &kern, const MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);
    is_updating = true;

    // make a copy of the queue, this way we have no issue if it is modified in a callback
    std::vector<ngs::Voice *> queue_copy = queue;

    // Do a first routine to clear inputs from previous update session
    for (ngs::Voice *voice : queue_copy) {
        voice->inputs.reset_inputs();
    }

    for (ngs::Voice *voice : queue_copy) {
        // Modify the state, in peace....
        auto voice_mutex = voice->mutex();
        auto vdatas = voice->datas();
        if (!voice_mutex || !vdatas)
            continue;
        std::unique_lock<std::mutex> voice_lock(*voice_mutex);
        memset(voice->products, 0, sizeof(voice->products));

        const bool keyed_off = voice->state == VOICE_STATE_FINALIZING;
        bool finished = keyed_off;
        uint32_t finished_module = 0;

        for (size_t i = 0; !keyed_off && i < voice->rack->modules.size(); i++) {
            if (voice->rack->modules[i]) {
                if (voice->rack->modules[i]->process(kern, mem, thread_id, (*vdatas)[i], scheduler_lock, voice_lock)) {
                    finished = true;
                    finished_module = voice->rack->modules[i]->module_id();
                }
            }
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
        OperationPending op = operations_pending.front();
        operations_pending.pop();

        switch (op.type) {
        case PendingType::ReleaseRack:
            release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
            // Run the callback outside the scheduler lock, like the finished callback above and the
            // module callbacks do: guest code may call back into NGS (for example sceNgsRackInit,
            // which takes systems_mutex and the scheduler mutex), and holding scheduler.mutex here
            // would deadlock with a thread that holds systems_mutex and waits for this scheduler lock.
            scheduler_lock.unlock();
            kern.get_thread(thread_id)->call_guest(op.release_data.callback, { Ptr<void>(op.release_data.rack, mem).address() });
            scheduler_lock.lock();
            break;
        }
    }

    is_updating = false;
    condvar.notify_all();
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
    auto dep_table = source->rack ? source->rack->patch_table_for(Ptr<Voice>(source, mem), mem) : nullptr;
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

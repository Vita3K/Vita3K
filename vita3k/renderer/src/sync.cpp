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

#include <chrono>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>

#include <renderer/functions.h>
#include <util/tracy.h>

namespace renderer {
COMMAND(handle_nop) {
    TRACY_FUNC_COMMANDS(handle_nop);
    // Signal back to client
    int code_to_finish = helper.pop<int>();
    complete_command(renderer, helper, code_to_finish);
}

COMMAND(handle_signal_sync_object) {
    TRACY_FUNC_COMMANDS(handle_signal_sync_object);
    SceGxmSyncObject *sync = helper.pop<Ptr<SceGxmSyncObject>>().get(mem);
    const uint32_t timestamp = helper.pop<uint32_t>();

    // The work that waits for the sync object may read what the queued work writes. The guest can destroy the object after
    // its last signal, so that one must not overtake the others.
    if ((features.enable_memory_mapping && config.current_config.high_accuracy) || renderer.completions.overlaps(0, UINT32_MAX)
        || renderer.completions.has_signal(sync)) {
        renderer.completions.push(SyncObjectSignal{ sync, timestamp });
    } else {
        renderer::subject_done(sync, timestamp);
    }
}

COMMAND(handle_wait_sync_object) {
    TRACY_FUNC_COMMANDS(handle_wait_sync_object);
    SceGxmSyncObject *sync = helper.pop<Ptr<SceGxmSyncObject>>().get(mem);
    const uint32_t timestamp = helper.pop<uint32_t>();

    // The thread that signals it may wait for a CPU read first
    while (renderer::wishlist(sync, timestamp, 500) == SyncWaitResult::TimedOut) {
        run_cpu_reads(renderer);
        renderer.completions.run(renderer, mem, true);
    }
}

COMMAND(handle_destroy_sync_object) {
    TRACY_FUNC_COMMANDS(handle_destroy_sync_object);
    const std::unique_ptr<std::function<void()>> free(helper.pop<std::function<void()> *>());

    // The queued work may still signal it
    renderer.completions.push(HostWork{ std::move(*free) });
}

COMMAND(handle_notification) {
    TRACY_FUNC_COMMANDS(handle_notification);
    SceGxmNotification notif = helper.pop<SceGxmNotification>();

    // Earlier work, such as a transfer that waits for a surface, must not be overtaken
    renderer.completions.push(NotificationSignal{ {}, notif, &mem });
    renderer.completions.run(renderer, mem, false);
}

COMMAND(handle_set_screen_filter) {
    TRACY_FUNC_COMMANDS(handle_set_screen_filter);
    std::unique_ptr<std::string> filter(helper.pop<std::string *>());

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        dynamic_cast<gl::GLState &>(renderer).set_screen_filter(*filter);
        break;

    case Backend::Vulkan:
        dynamic_cast<vulkan::VKState &>(renderer).screen_renderer.set_filter(*filter);
        break;
    }
}

static void frame_vertices_read(State &state) {
    {
        const std::lock_guard<std::mutex> lock(state.notification_mutex);
        state.frames_read++;
    }
    state.notification_ready.notify_all();
}

COMMAND(new_frame) {
    TRACY_FUNC_COMMANDS(new_frame);
    // Without memory mapping the draws already copied the vertices
    if (!features.enable_memory_mapping)
        frame_vertices_read(renderer);

    if (renderer.current_backend == Backend::Vulkan)
        vulkan::new_frame(static_cast<vulkan::VKState &>(renderer));

    // With it the GPU reads them itself, for a scene that is still open only since new_frame() submitted its draws
    if (features.enable_memory_mapping)
        renderer.completions.push(HostWork{ [&renderer]() { frame_vertices_read(renderer); } });
}

// Client side function
void finish(State &state, Context *context) {
    // Add NOP then wait for it
    renderer::send_single_command(state, context, renderer::CommandOpcode::Nop, true, 1);

    // unblock game threads if shutting down
    if (state.render_abort.load(std::memory_order_relaxed))
        return;

    state.completions.finish();
}

int wait_for_status(State &state, int *status, int signal, bool wake_on_equal) {
    std::unique_lock<std::mutex> lock(state.command_finish_one_mutex);
    const bool wake_on_unequal = !wake_on_equal;
    if ((*status == signal) ^ wake_on_unequal) {
        // Signaled, return
        return *status;
    }

    // unblock threads if shutting down
    state.command_finish_one.wait(lock, [&]() {
        return state.render_abort.load(std::memory_order_relaxed)
            || ((*status == signal) ^ wake_on_unequal);
    });
    return *status;
}

SyncWaitResult wishlist(SceGxmSyncObject *sync_object, const uint32_t timestamp, const int32_t timeout_micros) {
    auto &sync_state = sync_object->state();
    std::unique_lock<std::mutex> lock(sync_state.lock);
    if (sync_state.timestamp_current < timestamp) {
        const auto &pred = [&]() {
            return sync_state.being_deleted || sync_state.timestamp_current >= timestamp;
        };

        if (timeout_micros == -1) {
            sync_state.cond.wait(lock, pred);
        } else if (!sync_state.cond.wait_for(lock, std::chrono::microseconds(timeout_micros), pred)) {
            return SyncWaitResult::TimedOut;
        }
    }
    if (sync_state.being_deleted)
        return SyncWaitResult::Shutdown;
    return SyncWaitResult::Ready;
}

void subject_done(SceGxmSyncObject *sync_object, const uint32_t timestamp) {
    auto &sync_state = sync_object->state();
    assert(sync_state.timestamp_ahead >= timestamp);
    {
        std::unique_lock<std::mutex> lock(sync_state.lock);
        sync_state.timestamp_current = std::max(sync_state.timestamp_current.load(), timestamp);
    }
    // maybe notify_one is enough
    sync_state.cond.notify_all();
}

void end_frame(State &state) {
    const std::lock_guard<std::mutex> lock(state.notification_mutex);
    state.frames_ended++;
}

bool wait_for_vertices(State &state, int32_t timeout_millis) {
    std::unique_lock<std::mutex> lock(state.notification_mutex);
    const uint32_t frame = state.frames_ended - 1;
    const auto read = [&]() {
        return static_cast<int32_t>(state.frames_read - frame) >= 0 || state.render_abort.load(std::memory_order_relaxed);
    };
    if (timeout_millis != -1)
        return state.notification_ready.wait_for(lock, std::chrono::milliseconds(timeout_millis), read);
    state.notification_ready.wait(lock, read);
    return true;
}

uint32_t wait_for_signal(State &state, uint32_t count) {
    std::unique_lock<std::mutex> lock(state.notification_mutex);
    state.notification_ready.wait_for(lock, std::chrono::milliseconds(100), [&]() {
        return state.signal_count != count || state.render_abort.load(std::memory_order_relaxed);
    });
    return state.signal_count;
}

void submit_command_list(State &state, renderer::Context *context, CommandList &command_list) {
    command_list.context = context;
    state.command_buffer_queue.push(std::move(command_list));
}
} // namespace renderer

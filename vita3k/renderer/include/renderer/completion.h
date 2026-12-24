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

#include <renderer/color_store.h>
#include <renderer/gxm_types.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <variant>
#include <vector>

struct MemState;

namespace renderer {

struct State;
struct SurfaceTracking;

// Host memory the GPU copies a surface to
struct ReadbackBuffer {
    size_t capacity = 0;

    virtual ~ReadbackBuffer() = default;
    // The first size bytes until unmap(), null if they can't be read
    virtual const uint8_t *map(size_t size) = 0;
    virtual void unmap() {}
};

// Readback buffers that wait for their next use. They are only destroyed on the render thread, by take() and clear().
class ReadbackBufferPool {
public:
    // The smallest buffer of at least size bytes, null if there is none
    std::unique_ptr<ReadbackBuffer> take(size_t size);
    // Can be called on any thread
    void give(std::unique_ptr<ReadbackBuffer> buffer);
    void clear();

private:
    std::mutex mutex;
    std::vector<std::unique_ptr<ReadbackBuffer>> buffers;
    size_t free_bytes = 0;
};

// Wait for a fence of the backend, see State::wait_fence()
struct GpuWait {
    uint64_t fence;
};

// Write the pixels the GPU copied to a surface in guest memory
struct SurfaceStore {
    SurfaceDesc surface;
    // How the pixels of a color surface are in the buffer, see host_samples_size() for the samples of a depth stencil surface
    HostPixels pixels = HostPixels::Guest;
    uint32_t row_bytes = 0;
    // The pixels are in buffer or at mapped. With neither the GPU already wrote them to guest memory.
    std::unique_ptr<ReadbackBuffer> buffer;
    const uint8_t *mapped = nullptr;
    // Watch for the next CPU read once the pixels are there
    bool watch_reads = false;
    // Tracks the CPU writes to the surface, null if nothing does
    std::shared_ptr<SurfaceTracking> tracking;
};

// Signal the notifications of a scene
struct NotificationSignal {
    SceGxmNotification vertex;
    SceGxmNotification fragment;
};

// Signal a sync object
struct SyncObjectSignal {
    SceGxmSyncObject *sync;
    uint32_t timestamp;
};

// Anything else that waits for the work before it, with the guest memory it writes from begin to end
struct HostWork {
    std::function<void()> run;
    Address begin = 0;
    Address end = 0;
    // It also reads guest memory, which the transfers after it must not change
    bool is_transfer = false;
};

using CompletionWork = std::variant<GpuWait, SurfaceStore, NotificationSignal, SyncObjectSignal, HostWork>;

// Work the guest sees once the GPU is done, in the order it was queued: first the pixels and results of a scene are
// written to guest memory, then its notifications are signaled. A backend that can wait for the GPU on any thread
// starts a thread for it, the others run it on the render thread.
class CompletionQueue {
public:
    void push(CompletionWork &&work);

    bool empty();
    // Whether the work runs on a thread of the queue instead of in run()
    bool has_thread() const {
        return thread.joinable();
    }
    // Whether queued work writes guest memory between begin and end
    bool overlaps(Address begin, Address end);
    bool has_transfer();
    // The position after the last queued work that writes guest memory between begin and end, see finish()
    std::optional<uint32_t> find_write_to(Address begin, Address end);
    // Whether a signal of the sync object is queued
    bool has_signal(const SceGxmSyncObject *sync);
    // Whether the CPU may still read or write guest memory between begin and end for queued work. The memory a transfer
    // reads is not known, so any transfer counts.
    bool cpu_uses(Address begin, Address end);

    // Runs the queued work on the calling thread, unless the queue has its own thread. Without wait, it stops at the
    // first work the GPU has not finished.
    void run(State &state, MemState &mem, bool wait);
    // How much work was queued so far
    uint32_t position();
    // Waits until the thread has run the work queued before position
    void finish(uint32_t position);
    // Waits until the thread has run everything queued so far
    void finish();

    void start_thread(State &state, MemState &mem);
    // Ends the thread and drops the work it didn't run, once the GPU no longer uses it. Nothing can be queued or
    // waited for meanwhile, so the render thread must have ended.
    void stop(State &state);

private:
    // Runs the oldest work, false if the GPU has not finished it
    bool run_front(State &state, MemState &mem, bool wait);
    void thread_function(State &state, MemState &mem);

    std::mutex mutex;
    std::condition_variable pushed;
    std::condition_variable popped;
    std::deque<CompletionWork> queue;
    // How many works were queued and done, they wrap around
    uint32_t pushed_count = 0;
    uint32_t popped_count = 0;
    bool stopping = false;
    std::thread thread;
};

} // namespace renderer

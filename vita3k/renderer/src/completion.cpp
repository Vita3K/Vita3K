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

#include <renderer/completion.h>

#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/surface_tracking.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <util/log.h>
#include <util/overloaded.h>

#include <algorithm>

namespace renderer {

// Enough for a few full-screen surfaces
static constexpr size_t MAX_FREE_READBACK_BYTES = 128 * 1024 * 1024;

std::unique_ptr<ReadbackBuffer> ReadbackBufferPool::take(size_t size) {
    const std::lock_guard<std::mutex> lock(mutex);
    while (free_bytes > MAX_FREE_READBACK_BYTES) {
        free_bytes -= buffers.front()->capacity;
        buffers.erase(buffers.begin());
    }

    auto best = buffers.end();
    for (auto it = buffers.begin(); it != buffers.end(); ++it) {
        if ((*it)->capacity >= size && (best == buffers.end() || (*it)->capacity < (*best)->capacity))
            best = it;
    }
    if (best == buffers.end())
        return nullptr;

    std::unique_ptr<ReadbackBuffer> buffer = std::move(*best);
    buffers.erase(best);
    free_bytes -= buffer->capacity;
    return buffer;
}

void ReadbackBufferPool::give(std::unique_ptr<ReadbackBuffer> buffer) {
    const std::lock_guard<std::mutex> lock(mutex);
    free_bytes += buffer->capacity;
    buffers.push_back(std::move(buffer));
}

void ReadbackBufferPool::clear() {
    const std::lock_guard<std::mutex> lock(mutex);
    buffers.clear();
    free_bytes = 0;
}

static void run_color_store(State &state, MemState &mem, SurfaceStore &store) {
    const SurfaceDesc &surface = store.surface;
    const uint8_t *pixels = nullptr;
    if (store.buffer) {
        pixels = store.buffer->map(surface.samples ? host_samples_size(surface) : static_cast<size_t>(store.row_bytes) * surface.height);
        if (!pixels)
            LOG_ERROR("Could not read back a surface, the guest surface at {} is left unchanged", log_hex(surface.address));
    }

    if (pixels) {
        const GuestMemoryRange range{ surface.address, surface.end() - surface.address };
        const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
        if (!pin || !is_writable_addr_len(mem, range.address, range.size) || !prepare_guest_memory_write(mem, range.address, range.size)) {
            LOG_ERROR("Could not write surface to guest memory at {}", log_hex(surface.address));
        } else {
            std::vector<uint8_t> staging;
            uint8_t *guest;
            if (mem.use_page_table) {
                staging.resize(range.size);
                guest = staging.data();
            } else {
                guest = Ptr<uint8_t>(surface.address).get(mem);
            }
            if (guest) {
                const layout::Rect rect{ 0, 0,
                    std::min({ surface.drawn_width ? surface.drawn_width : surface.width, surface.width, MAX_ROW_PIXELS }),
                    std::min(surface.drawn_height ? surface.drawn_height : surface.height, surface.height) };
                if (surface.samples)
                    store_depth_stencil(surface, guest, pixels);
                else
                    store_color_surface(surface, guest, store.pixels, pixels, store.row_bytes, rect);
                bool written = true;
                if (mem.use_page_table) {
                    const uint32_t bpp = gxm::bits_per_pixel(gxm::get_base_format(surface.format)) / 8;
                    const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, bpp };
                    const layout::Rect written_rect = surface.samples ? layout::Rect{ 0, 0, std::min(surface.width, MAX_ROW_PIXELS), surface.height } : rect;
                    std::vector<GuestMemoryRange> writes;
                    written = bpp && layout::for_each_span(image, written_rect, [&](uint32_t first, uint32_t count) {
                        const uint64_t offset = uint64_t(first) * bpp;
                        const uint64_t size = uint64_t(count) * bpp;
                        if (offset + size > range.size)
                            return false;
                        writes.push_back({ range.address + static_cast<uint32_t>(offset), static_cast<uint32_t>(size) });
                        return true;
                    });
                    if (written && !write_pinned_guest_memory_ranges(mem, range, staging.data(), writes))
                        written = false;
                }
                if (!written)
                    LOG_ERROR("Could not write surface to guest memory at {}", log_hex(surface.address));
                // The next CPU access must be seen before the guest knows the pixels are there
                if (written && store.tracking)
                    track_surface(mem, store.tracking);
            } else {
                LOG_ERROR("Could not access guest surface at {}", log_hex(surface.address));
            }
        }
        if (pin)
            unpin_guest_memory(mem, pin);
    }

    // The GPU wrote to guest memory itself, which doesn't end the protection
    if (!store.buffer && store.tracking && !store.tracking->tracked)
        track_surface(mem, store.tracking);

    if (store.buffer)
        store.buffer->unmap();
    if (store.watch_reads)
        state.surface_state(mem)->cpu_read_watch.watch(state, mem, surface);
}

void CompletionQueue::push(CompletionWork &&work) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        queue.push_back(std::move(work));
        pushed_count++;
    }
    pushed.notify_one();
}

bool CompletionQueue::empty() {
    const std::lock_guard<std::mutex> lock(mutex);
    return queue.empty();
}

static bool writes_to(const CompletionWork &work, Address begin, Address end) {
    if (const auto *store = std::get_if<SurfaceStore>(&work))
        return store->surface.address < end && begin < store->surface.end();
    if (const auto *host_work = std::get_if<HostWork>(&work))
        return host_work->begin < end && begin < host_work->end;
    return false;
}

bool CompletionQueue::overlaps(Address begin, Address end) {
    return find_write_to(begin, end).has_value();
}

bool CompletionQueue::has_transfer() {
    const std::lock_guard<std::mutex> lock(mutex);
    return std::ranges::any_of(queue, [](const CompletionWork &work) {
        const auto *host_work = std::get_if<HostWork>(&work);
        return host_work && host_work->is_transfer;
    });
}

std::optional<uint32_t> CompletionQueue::find_write_to(Address begin, Address end) {
    const std::lock_guard<std::mutex> lock(mutex);
    uint32_t position = pushed_count;
    for (auto work = queue.rbegin(); work != queue.rend(); ++work, --position) {
        if (writes_to(*work, begin, end))
            return position;
    }
    return std::nullopt;
}

bool CompletionQueue::has_signal(const SceGxmSyncObject *sync) {
    const std::lock_guard<std::mutex> lock(mutex);
    return std::ranges::any_of(queue, [&](const CompletionWork &work) {
        const auto *signal = std::get_if<SyncObjectSignal>(&work);
        return signal && signal->sync == sync;
    });
}

bool CompletionQueue::cpu_uses(Address begin, Address end) {
    const std::lock_guard<std::mutex> lock(mutex);
    return std::ranges::any_of(queue, [&](const CompletionWork &work) {
        if (const auto *store = std::get_if<SurfaceStore>(&work))
            return store->buffer && store->surface.address < end && begin < store->surface.end();
        if (const auto *host_work = std::get_if<HostWork>(&work))
            return host_work->is_transfer || (host_work->begin < end && begin < host_work->end);
        return false;
    });
}

bool CompletionQueue::run_front(State &state, MemState &mem, bool wait) {
    CompletionWork *work;
    {
        // Only this thread removes works, so the oldest one stays where it is
        const std::lock_guard<std::mutex> lock(mutex);
        work = &queue.front();
    }

    const bool done = std::visit(overloaded{
                                     [&](GpuWait &gpu) {
                                         return state.wait_fence(gpu.fence, wait);
                                     },
                                     [&](SurfaceStore &store) {
                                         run_color_store(state, *store.mem, store);
                                         return true;
                                     },
                                     [&](NotificationSignal &signal) {
                                         signal_notifications(state, *signal.mem, signal.vertex, signal.fragment);
                                         return true;
                                     },
                                     [&](SyncObjectSignal &signal) {
                                         subject_done(signal.sync, signal.timestamp);
                                         return true;
                                     },
                                     [&](HostWork &host_work) {
                                         host_work.run();
                                         return true;
                                     } },
        *work);
    if (!done)
        return false;

    // The work is destroyed after the lock is let go
    CompletionWork finished;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        finished = std::move(queue.front());
        queue.pop_front();
        popped_count++;
    }
    popped.notify_all();
    if (auto *store = std::get_if<SurfaceStore>(&finished); store && store->buffer)
        state.readback_buffers.give(std::move(store->buffer));
    return true;
}

void CompletionQueue::run(State &state, MemState &mem, bool wait) {
    if (has_thread())
        return;

    while (!empty()) {
        if (!run_front(state, mem, wait) && !wait)
            return;
    }
}

uint32_t CompletionQueue::position() {
    const std::lock_guard<std::mutex> lock(mutex);
    return pushed_count;
}

void CompletionQueue::finish(uint32_t position) {
    if (!has_thread())
        return;

    std::unique_lock<std::mutex> lock(mutex);
    popped.wait(lock, [&]() { return static_cast<int32_t>(popped_count - position) >= 0; });
}

void CompletionQueue::finish() {
    finish(position());
}

void CompletionQueue::thread_function(State &state, MemState &mem) {
    mark_renderer_thread();
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            pushed.wait(lock, [&]() { return stopping || !queue.empty(); });
            if (stopping)
                return;
        }
        run_front(state, mem, true);
    }
}

void CompletionQueue::start_thread(State &state, MemState &mem) {
    if (!has_thread())
        thread = std::thread(&CompletionQueue::thread_function, this, std::ref(state), std::ref(mem));
}

void CompletionQueue::stop(State &state) {
    if (has_thread()) {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        pushed.notify_all();
        thread.join();
        stopping = false;
    }

    // The GPU may still write to the buffers of the stores
    for (CompletionWork &work : queue) {
        if (const auto *gpu = std::get_if<GpuWait>(&work)) {
            while (!state.wait_fence(gpu->fence, true)) {
            }
        }
    }
    queue.clear();
    // Older positions stay done
    popped_count = pushed_count;
}

} // namespace renderer

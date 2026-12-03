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

#include <gxm/types.h>
#include <mem/ptr.h>

#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

struct EmuEnvState;
struct SceGxmContext;
struct SceGxmRenderTarget;

struct SceGxmInitializeParams {
    uint32_t flags = 0;
    uint32_t displayQueueMaxPendingCount = 0;
    Ptr<void> displayQueueCallback;
    uint32_t displayQueueCallbackDataSize = 0;
    uint32_t parameterBufferSize = 0;
};

// An entry of the display queue
struct DisplayQueueEntry {
    // The flip waits for the work queued before on both buffers
    Ptr<SceGxmSyncObject> old_sync;
    Ptr<SceGxmSyncObject> new_sync;
    uint32_t old_sync_timestamp;
    uint32_t new_sync_timestamp;
    bool frame_predicted;
    Address callback_data;
};

// The display queue: a ring of a power of two entries, flipped in order by its thread
struct DisplayQueue {
    // The most entries, for maxPendingCount 16
    static constexpr uint32_t MAX_ENTRIES = 16;

    // How many entries were flipped and how many were added
    std::atomic<uint32_t> read_index{ 0 };
    std::atomic<uint32_t> write_index{ 0 };
    uint32_t max_pending = 0;
    uint32_t mask = 0;
    std::array<DisplayQueueEntry, MAX_ENTRIES> entries;
    Address callback = 0;
    SceSize callback_data_size = 0;
    // Set by sceGxmTerminate, the thread then flips what is left and ends
    std::atomic<bool> exit{ false };
    // 0 without a queue
    SceUID thread = 0;
    // An entry was added
    SceUID ready_event = 0;
    // An entry was flipped
    SceUID complete_event = 0;
    // The guest memory of the callback data of the entries
    Address callback_data = 0;
};

struct MemoryMapInfo {
    Address offset;
    std::uint32_t size;
    std::uint32_t perm;
};

struct GxmState {
    SceGxmInitializeParams params;
    SceUInt32 compat_mask = 0;

    DisplayQueue display_queue;

    // global timestamp used by sync objects
    std::atomic<uint32_t> global_timestamp{ 1 };
    // last display operation, as given by the global timestamp
    uint32_t last_display_global = 0;

    Ptr<uint32_t> notification_region;

    std::mutex sync_objects_mutex;
    std::unordered_set<SceGxmSyncObject *> sync_objects;

    std::map<Address, MemoryMapInfo> memory_mapped_regions;
    std::mutex callback_lock;
    std::unordered_map<SceGxmContext *, Address> immediate_contexts;
    Address last_immediate_context = 0;
    std::unordered_map<SceGxmContext *, Address> deferred_contexts;
    std::unordered_map<SceGxmRenderTarget *, Address> render_targets;

    void deinit() {
        {
            const std::lock_guard<std::mutex> lock(sync_objects_mutex);
            sync_objects.clear();
        }

        memory_mapped_regions.clear();
        display_queue.thread = 0;
        params = {};
        global_timestamp = 1;
        last_display_global = 0;
        notification_region = Ptr<uint32_t>(0);
        immediate_contexts.clear();
        last_immediate_context = 0;
        deferred_contexts.clear();
        render_targets.clear();
    }
};

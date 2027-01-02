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
#include <kernel/memory.h>
#include <mem/ptr.h>

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct EmuEnvState;
struct MemState;
struct SceGxmContext;
struct SceGxmRenderTarget;
struct SceGxmSyncObjectState;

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
    Address callback_data;
};

// The display queue: a ring of a power of two entries, flipped in order by its thread
struct DisplayQueue {
    // The most entries, for maxPendingCount 16
    static constexpr uint32_t MAX_ENTRIES = 16;

    // How many entries were flipped and how many were added
    std::atomic<uint32_t> read_index{ 0 };
    std::atomic<uint32_t> write_index{ 0 };
    // When the callback that runs now was called, in milliseconds of the steady clock. 0 while none runs
    std::atomic<int64_t> callback_start{ 0 };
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

// The heaps an app maps its memory into for the GPU: the one of sceGxmMapMemory and the two of the
// USSE maps
enum class GpuHeap : std::uint8_t {
    Memory,
    VertexUsse,
    FragmentUsse,
};

// A range the app mapped for the GPU
struct MemoryMapInfo {
    Address base;
    std::uint32_t size;
    std::uint32_t perm;
    GpuHeap heap;
    // Where a USSE mapping is in its heap, from the heap's base
    std::uint32_t heap_offset;
    // The lock ref on the block that holds the range
    std::optional<MemBlockLock> referenced;
};

// A block registered with the GPU driver
struct GpuMemBlock {
    // The UID the app registered it with
    SceUID inputUid;
    // The driver's lock ref on it
    MemBlockLock referenced;
    // Whether the driver took it away from the app, and maps it for the app again when it goes
    SceUInt32 restoreMapping;
};

// The bits of GxmState::compat_mask, which apps built for an older system software have

// Before 2.00: a depth stride only has to hold the pixels of the valid region, not its tiles
inline constexpr SceUInt32 COMPAT_DEPTH_STRIDE_PIXELS = 0x400;
// Before 2.50: the scale mode and the type of a color surface aren't checked
inline constexpr SceUInt32 COMPAT_NO_SURFACE_MODE_CHECKS = 0x2000;
// Before 3.10: a color surface is enabled if it has data, whatever its flag is
inline constexpr SceUInt32 COMPAT_COLOR_ENABLED_BY_DATA = 0x8000;
// Before 3.10: the U8S8S8U8 color surface format is allowed
inline constexpr SceUInt32 COMPAT_OLD_COLOR_FORMATS = 0x10000;
// Before 3.10: the size of a USSE map isn't checked
inline constexpr SceUInt32 COMPAT_USSE_ANY_SIZE = 0x20000;

struct GxmPrecomputedProgramInfo {
    uint16_t texture_count;
    uint16_t buffer_count;
    uint16_t stream_count = 1;
};

struct GxmState {
    SceGxmInitializeParams params;
    SceUInt32 compat_mask = 0;
    uint32_t vsh_init_flags = 0;

    std::mutex process_states_mutex;
    bool process_states_shutdown = false;
    std::unordered_map<MemState *, std::shared_ptr<GxmState>> process_states;

    DisplayQueue display_queue;
    std::mutex display_queue_add_mutex;
    bool display_queue_closed = false;
    SceUID display_queue_thread = 0;

    // The 1 MiB "SceGxmDriver" block libgxm takes at initialize, with the context slots and the notification region in it
    SceUID driver_block_uid = 0;
    // The "SceGxmParamBuffer" block libgxm takes at initialize
    SceUID parameter_buffer_uid = 0;
    // The blocks registered for the GPU and the ranges mapped for it, under this mutex
    std::mutex gpu_mem_blocks_mutex;
    std::vector<GpuMemBlock> gpu_mem_blocks;
    // The ones of a heap in order of base. Mappings of a heap that have a size never overlap, and
    // those of size 0 stack at one base before the one with a size.
    std::vector<MemoryMapInfo> memory_mapped_regions;
    // The slots of the immediate contexts, which tell how far their ring buffers were read
    Ptr<uint32_t> context_slots;
    Ptr<uint32_t> notification_region;
    // Set by sceGxmInitialize and cleared by sceGxmTerminate
    bool initialized = false;

    std::mutex sync_objects_mutex;
    std::unordered_set<SceGxmSyncObject *> sync_objects;
    // Those the app destroyed while the renderer still uses them, under the same mutex
    std::unordered_set<SceGxmSyncObject *> destroyed_sync_objects;
    std::unordered_map<SceGxmSyncObject *, size_t> display_sync_refs;
    std::unordered_map<SceGxmSyncObject *, uint32_t> vsh_opened_sync_objects;
    std::mutex vsh_sync_objects_mutex;
    std::unordered_map<uint32_t, std::shared_ptr<SceGxmSyncObjectState>> vsh_sync_objects;

    std::mutex program_info_mutex;
    std::unordered_map<Address, GxmPrecomputedProgramInfo> vertex_program_info;
    std::unordered_map<Address, GxmPrecomputedProgramInfo> fragment_program_info;

    std::mutex callback_allocations_mutex;
    std::unordered_map<Address, Address> callback_allocation_bases;

    // The contexts that exist, and a bit for each context slot in use, under this mutex
    std::mutex contexts_mutex;
    std::unordered_set<SceGxmContext *> contexts;
    uint64_t used_context_slots = 0;
    std::mutex callback_lock;
    std::unordered_map<SceGxmContext *, Address> immediate_contexts;
    std::unordered_map<SceGxmContext *, Address> deferred_contexts;
    std::map<Address, uint32_t> context_host_regions;
    Address last_immediate_context = 0;
    // Whether a context has a scene open, only one at a time can
    std::atomic<bool> scene_open = false;

    // The render targets that exist, under this mutex
    std::mutex render_targets_mutex;
    std::unordered_map<SceGxmRenderTarget *, Address> render_targets;

    bool owns_immediate_context(SceGxmContext *context) const {
        return immediate_contexts.contains(context);
    }

    void deinit() {
        {
            const std::lock_guard<std::mutex> lock(process_states_mutex);
            for (auto &[_, state] : process_states)
                state->deinit();
            process_states.clear();
            process_states_shutdown = false;
        }

        {
            const std::lock_guard<std::mutex> lock(sync_objects_mutex);
            sync_objects.clear();
            destroyed_sync_objects.clear();
            display_sync_refs.clear();
            vsh_opened_sync_objects.clear();
        }
        {
            const std::lock_guard<std::mutex> lock(vsh_sync_objects_mutex);
            vsh_sync_objects.clear();
        }
        {
            const std::lock_guard<std::mutex> lock(program_info_mutex);
            vertex_program_info.clear();
            fragment_program_info.clear();
        }
        {
            const std::lock_guard<std::mutex> lock(callback_allocations_mutex);
            callback_allocation_bases.clear();
        }

        memory_mapped_regions.clear();
        display_queue.thread = 0;
        display_queue_closed = false;
        params = {};
        driver_block_uid = 0;
        parameter_buffer_uid = 0;
        gpu_mem_blocks.clear();
        context_slots = Ptr<uint32_t>(0);
        notification_region = Ptr<uint32_t>(0);
        initialized = false;
        {
            const std::lock_guard<std::mutex> lock(contexts_mutex);
            contexts.clear();
            used_context_slots = 0;
        }
        const std::lock_guard<std::mutex> lock(render_targets_mutex);
        vsh_init_flags = 0;
        display_queue_thread = 0;
        immediate_contexts.clear();
        deferred_contexts.clear();
        context_host_regions.clear();
        last_immediate_context = 0;
        render_targets.clear();
    }
};

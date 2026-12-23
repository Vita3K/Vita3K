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

#include <atomic>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

struct MemState;

namespace renderer {

struct State;

// Tracks what the CPU does with the memory of a surface. The fault handler sets the flags.
struct SurfaceTracking {
    Address begin = 0;
    std::atomic<uint32_t> size{ 0 };
    // The CPU wrote to the surface after its last store
    std::atomic<bool> written{ false };
    // Its pages are protected since track_surface()
    std::atomic<bool> tracked{ false };
};

// Protects the memory of the surface until the next CPU write
void track_surface(MemState &mem, const std::shared_ptr<SurfaceTracking> &tracking);

// Knows which surfaces guest memory has newer pixels of, since the CPU or a transfer wrote to them after their last
// scene. Only for the render thread.
class SurfaceWrites {
public:
    // The next begin_scene() is for another scene
    void end_scene();
    // A scene starts to draw to an image, so the writes before it no longer count. Whether the image must be loaded from
    // guest memory first, which then has all its pixels. The image can be larger than the surface of the scene. is_new is
    // for one that nothing was drawn to. Does nothing for an image the scene already draws to.
    bool begin_scene(State &state, MemState &mem, const ColorSurfaceDesc &image, bool is_new);
    // A transfer writes between begin and end. The image of the surface at filled gets the same pixels, 0 for none.
    void mark_written(Address begin, Address end, Address filled);
    // Whether something wrote to the surface at address after its last scene
    bool is_written(Address address) const;
    // The last scene, which drew to surface, is stored
    void mark_stored(const ColorSurfaceDesc &surface);
    // What tracks the CPU writes to the surface at address, null if nothing does
    std::shared_ptr<SurfaceTracking> get_tracking(Address address) const;

    void clear();

private:
    struct Surface {
        ColorSurfaceDesc image;
        Address end = 0;
        // Null if the memory can't be protected
        std::shared_ptr<SurfaceTracking> tracking;
        // By a transfer, or by the store of a surface that covers this one
        bool overwritten = false;
        // Guest memory has all the pixels of the image, and had them before the last scene
        bool stored = false;
        bool stored_before = false;

        bool is_written() const {
            return overwritten || (tracking && tracking->written);
        }
    };

    // Whether guest memory has what the scenes drew between begin and end, or something newer
    bool has_pixels(Address begin, Address end) const;

    std::map<Address, Surface> surfaces;
    // The size of the largest one, none that starts further below an address can reach it
    uint32_t largest = 0;
    // The image the current scene draws to, 0 for none
    Address scene_image = 0;
};

// Finds the surfaces the CPU uses, by watching the memory of the ones that are not stored
class CpuReadWatch {
public:
    // Whether the scene that just ended must store the surface. Watches its memory if not.
    // With surface sync, every scene stores a surface the CPU has accessed. The first read waits until the last scene
    // is stored. Without it, no read waits and the next few scenes after one are stored.
    bool should_store(State &state, MemState &mem, const ColorSurfaceDesc &surface);
    // Watches for the next read of a surface that was stored
    void watch(State &state, MemState &mem, const ColorSurfaceDesc &surface);

    // Asks the render thread to store the surface at address if its last scene was not. The result is ready once the
    // stores of the surface are done.
    std::future<void> request_store(Address address);
    struct StoreRequest {
        Address address;
        // Shared with the queued work, whatever happens to the thread that waits
        std::shared_ptr<std::promise<void>> done;
    };
    std::vector<StoreRequest> take_requests();

    // The surface at address if its last scene was not stored and must be now, since the CPU reads it
    std::optional<ColorSurfaceDesc> take_skipped(Address address);
    // The same for the surfaces the CPU could no longer be seen to read once something else uses the memory between begin
    // and end: the ones there, and the ones whose protection ends with it
    std::vector<ColorSurfaceDesc> take_skipped(MemState &mem, Address begin, Address end);
    // The same for the surfaces that a scene on another one overwrites only in part
    std::vector<ColorSurfaceDesc> take_overwritten(MemState &mem, const ColorSurfaceDesc &surface);

    void clear();

private:
    // What the fault handler tells about a surface
    struct Access {
        Address begin;
        std::atomic<Address> end;
        // The pages are still protected
        std::atomic<bool> armed{ false };
        std::atomic<bool> read{ false };
        std::atomic<bool> written{ false };
        // A thread waits for the surface to be stored, its request may still be to come
        std::atomic<bool> waited_for{ false };
        // The access was next to the surface, in one of its pages. A read there waits too, since the reads of the surface
        // after it don't fault.
        std::atomic<bool> outside{ false };
    };
    struct Surface {
        std::shared_ptr<Access> access;
        ColorSurfaceDesc desc;
        // Its last scene was not stored, with surface sync
        bool skipped = false;
        Address protect_end;
        // Scenes since the pages were protected
        uint32_t scenes = 0;
        // How many scenes still store the surface, without surface sync
        uint32_t stores = 0;
    };

    Surface &get_surface(const ColorSurfaceDesc &surface);
    // Takes the surface if its last scene was not stored and its memory still belongs to it
    static bool take_locked(MemState &mem, Surface &watched);
    void take_range_locked(MemState &mem, Address begin, Address end, std::vector<ColorSurfaceDesc> &taken);
    void watch_locked(State &state, MemState &mem, Surface &watched);

    // The stores can end on another thread than the one of the scenes
    std::mutex mutex;
    std::map<Address, Surface> surfaces;
    std::vector<StoreRequest> requests;
};

// Queues the stores the CPU reads wait for
void run_cpu_reads(State &state);

// Stores the surfaces whose last scene was not stored, before something uses the memory between begin and end. The ones
// whose protection that ends are stored too, since the CPU reads of them would no longer fault. Returns the range from
// begin to end with the stored surfaces added.
std::pair<Address, Address> store_skipped_surfaces(State &state, MemState &mem, Address begin, Address end);

// Waits until guest memory between begin and end holds what the scenes and transfers before wrote to it. For what the
// render thread or the draws read, whose accesses can't wait.
void finish_writes_to(State &state, MemState &mem, Address begin, Address end);

// Stores the surfaces that a new scene on surface overwrites only in part and whose last scene was not stored. The cache may
// replace them.
void store_overwritten_surfaces(State &state, MemState &mem, const ColorSurfaceDesc &surface);

} // namespace renderer

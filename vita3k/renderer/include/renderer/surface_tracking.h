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

#include <array>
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

// Where the pixels of a texture are
struct TextureSource {
    // The color surface whose image has them, 0 for none
    Address color = 0;
    // Whether they can be in a depth stencil surface
    bool depth_stencil = true;
};

// The parts of a surface that scenes drew to or transfers wrote to, each with its last scene
class DrawnParts {
public:
    void add(const ColorSurfaceDesc &part, uint32_t scene);
    // Something else wrote to all of this memory, so the parts in it are gone
    void remove_covered(const ColorSurfaceDesc &memory);
    // The last scene that drew any pixel of texture, 0 for none
    uint32_t last_scene(const ColorSurfaceDesc &texture) const;
    // Whether every pixel of texture is in a part from this scene or a later one
    bool contains_since(const ColorSurfaceDesc &texture, uint32_t scene) const;
    // Whether surface covers all that was drawn after this scene
    bool covered_since(const ColorSurfaceDesc &surface, uint32_t scene) const;

private:
    struct Part {
        ColorSurfaceDesc desc;
        uint32_t scene;
    };
    // Mostly one, a scene that draws to all of an older part replaces it
    std::vector<Part> parts;
};

// Knows which surfaces guest memory has newer pixels of, since the CPU or a transfer wrote to them after their last
// scene. Only for the render thread.
class SurfaceWrites {
public:
    // Another scene starts. Its color surface, only the part it can draw to.
    void next_scene(const std::optional<ColorSurfaceDesc> &color);
    // The scene uses these depth and stencil samples, and stores them to guest memory or not
    void use_samples(const std::optional<ColorSurfaceDesc> &depth, const std::optional<ColorSurfaceDesc> &stencil, bool stored);
    // A scene starts to draw to an image, so the writes before it no longer count. Whether the image must be loaded from
    // guest memory first, which then has all its pixels. The image can be larger than the surface of the scene. is_new is
    // for one that nothing was drawn to. Does nothing for an image the scene already draws to.
    bool begin_scene(State &state, MemState &mem, const ColorSurfaceDesc &image, bool is_new);
    // The image of the surface at address was loaded from guest memory
    void mark_loaded(Address address);
    // A transfer writes between begin and end. The image of the surface at filled gets the same pixels, 0 for none.
    void mark_written(Address begin, Address end, Address filled);
    // A transfer writes every pixel of memory, so the older depth and stencil there no longer count
    void overwrite_samples(const ColorSurfaceDesc &memory);
    // The image of the surface at address is gone
    void remove_image(Address address);
    // Which image has the pixels that a texture reads. With surface sync it must have the last ones drawn of all of them.
    // Without it guest memory doesn't have the pixels of the scenes, so it is the closest surface that starts at or below
    // the texture.
    TextureSource find_source(const State &state, const ColorSurfaceDesc &texture) const;
    // The last scene, which drew to surface, is stored
    void mark_stored(const ColorSurfaceDesc &surface);
    // What tracks the CPU writes to the surface at address, null if nothing does
    std::shared_ptr<SurfaceTracking> get_tracking(Address address) const;

    void clear();

private:
    struct Surface {
        ColorSurfaceDesc image;
        // With the parts from before the image was made, which only guest memory has
        DrawnParts drawn;
        // The first scene that drew to the image
        uint32_t image_scene = 0;
        // The image has the pixels of all the surfaces up to this scene, 0 if it was not loaded
        uint32_t loaded_scene = 0;
        // The renderer still has the image
        bool has_image = false;
        Address end = 0;
        // Null if the memory can't be protected
        std::shared_ptr<SurfaceTracking> tracking;
        // By a transfer, or by the store of a surface that covers this one
        bool overwritten = false;
        // Guest memory has all the pixels of the image
        bool stored = false;
        // It has all that was drawn up to this scene, 0 if nothing was stored
        uint32_t stored_scene = 0;

        bool is_written() const {
            return overwritten || (tracking && tracking->written);
        }
    };

    // Whether guest memory has what the scenes drew between begin and end, or something newer
    bool has_pixels(Address begin, Address end) const;

    std::map<Address, Surface> surfaces;
    // The size of the largest one, none that starts further below an address can reach it
    uint32_t largest = 0;
    // Adds what the current scene drew to its image. Until then its textures get what was there before it.
    void finish_image();
    // The same for its depth and stencil samples
    void finish_samples();

    // The image the current scene draws to, 0 for none
    Address scene_image = 0;
    // The part of its color surface the current scene can draw to
    std::optional<ColorSurfaceDesc> scene_color;
    uint32_t scene = 0;

    struct Samples {
        // By scenes that stored them to guest memory or not
        DrawnParts used;
        DrawnParts stored;
        // What transfers wrote over them, with the last scene before each transfer
        DrawnParts transfers;
    };
    std::map<Address, Samples> samples;
    // The depth and stencil samples the current scene uses, and whether it stores them
    std::array<std::optional<ColorSurfaceDesc>, 2> scene_samples;
    bool scene_samples_stored = false;
    uint32_t largest_samples = 0;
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

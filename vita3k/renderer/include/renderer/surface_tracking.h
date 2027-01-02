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
    // The depth surface whose image has them, 0 for none
    Address depth = 0;
    // The same for stencil. Only without surface sync, since guest memory has it otherwise.
    Address stencil = 0;
    // The sample of that depth or stencil at the start of the texture
    uint32_t column = 0;
    uint32_t row = 0;
};

// The parts of a surface that scenes drew to, each with its last scene
class DrawnParts {
public:
    void add(const SurfaceDesc &part, uint32_t scene);
    // The last scene that drew any pixel of texture, 0 for none
    uint32_t last_scene(const SurfaceDesc &texture) const;
    // Whether one part has every pixel of texture and is from this scene or a later one
    bool contains_since(const SurfaceDesc &texture, uint32_t scene) const;
    // Whether surface covers all that was drawn after this scene
    bool covered_since(const SurfaceDesc &surface, uint32_t scene) const;
    // Whether any part has depth or stencil samples of another format than surface
    bool has_other_samples(const SurfaceDesc &surface) const;
    // The last part of image with every pixel of texture, if it is from this scene or a later one
    std::optional<SurfaceDesc> find_last(const SurfaceDesc &image, const SurfaceDesc &texture, uint32_t scene) const;

private:
    struct Part {
        SurfaceDesc desc;
        uint32_t scene;
    };
    // In the order of their scenes. Mostly one, a scene that draws to all of an older part replaces it.
    std::vector<Part> parts;
};

// Depth with stencil in the same words is depth
enum class SamplesKind : uint8_t {
    Depth,
    Stencil,
};

// What the depth or stencil samples of a scene are when it starts
enum class SamplesStart {
    // The background values
    Background,
    // The ones the host image already has
    Image,
    // The ones in guest memory
    Memory,
};

// Knows which surfaces guest memory has newer pixels of, since the CPU or a transfer wrote to them after their last
// scene. Only for the render thread.
class SurfaceWrites {
public:
    // Another scene starts. Its color surface, only the part it can draw to.
    void next_scene(const std::optional<SurfaceDesc> &color);
    // The scene starts with the samples of loaded, which has none without a force load, and draws to the ones of drawn.
    // store is for a force store, and in_memory whether guest memory gets the stored depth and the stored stencil.
    SamplesStart begin_samples(const State &state, MemState &mem, const DepthStencilDesc &loaded, const DepthStencilDesc &drawn, bool store, std::array<bool, 2> in_memory);
    // Whether the first draw of the current scene replaces the image with the samples in guest memory
    bool loads_samples() const {
        return scene_start == SamplesStart::Memory;
    }
    // Whether that can happen to a scene with only stencil, since something can still write to the memory before the first draw
    bool can_load_stencil() const {
        return scene_samples_in_memory[std::to_underlying(SamplesKind::Stencil)];
    }
    // Whether guest memory has or gets the samples at address, and not only their image. It never gets multisampled ones.
    bool has_samples_in_memory(Address address, SamplesKind kind) const;
    // Of the last scene that drew to the depth or stencil samples at address
    SceGxmMultisampleMode get_multisample_mode(Address address, SamplesKind kind) const;
    // The first draw of the scene, from which on it changes the images and the memory of its surfaces
    void begin_draws(MemState &mem, SceGxmMultisampleMode multisample_mode);
    // The scene ends. Without draws it changed nothing.
    void end_samples();
    // A scene starts to draw to an image, so the writes before it no longer count. Whether the image must be loaded from
    // guest memory first, which then has all its pixels. The image can be larger than the surface of the scene. is_new is
    // for one that nothing was drawn to. Does nothing for an image the scene already draws to.
    bool begin_scene(State &state, MemState &mem, const SurfaceDesc &image, bool is_new);
    // The image of the surface at address was loaded from guest memory
    void mark_loaded(Address address);
    // A transfer or visibility results are written between begin and end. The image of the surface at filled gets the
    // same pixels, 0 for none.
    void mark_written(Address begin, Address end, Address filled);
    // The depth or stencil samples of the last scene that drew to them are stored
    void mark_samples_stored(const SurfaceDesc &surface);
    // The image of the depth or stencil samples at address lost them, before the current scene draws to it
    void remove_samples(Address address, SamplesKind kind);
    // The image of the surface at address is gone
    void remove_image(Address address);
    // Whether a scene on this color surface gets a new image that is loaded from memory. False for an image of another format,
    // since a game can switch between two of them in each frame, which would be slow with a store for each.
    bool loads_new_image(const SurfaceDesc &surface) const;
    // Which image has the pixels that a texture reads. With surface sync it must have the last ones drawn of all of them.
    // Without it guest memory doesn't have the pixels of the scenes, so it is the closest color surface that starts at or
    // below the texture, and the last drawn depth or stencil of those that do.
    TextureSource find_source(const State &state, const SceGxmTexture &gxm_texture) const;
    // The last drawn or loaded part of image with every pixel of texture, else the part of the current scene, else
    // image. Its size tells which host pixels have them.
    SurfaceDesc find_drawn(const SurfaceDesc &image, const SurfaceDesc &texture) const;
    // The last scene, which drew to surface, is stored
    void mark_stored(const SurfaceDesc &surface);
    // What tracks the CPU writes to the surface at address, null if nothing does
    std::shared_ptr<SurfaceTracking> get_tracking(Address address) const;
    // The same for the depth or stencil samples at address
    std::shared_ptr<SurfaceTracking> get_samples_tracking(const SurfaceDesc &surface) const;

    void clear();

private:
    struct Surface {
        SurfaceDesc image;
        // With the parts from before the image was made, which only guest memory has
        DrawnParts drawn;
        // Only the parts that the image has, and the loaded ones. The size of each tells which host pixels have it.
        DrawnParts image_parts;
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
        // By scenes on other surfaces, at least a part of it since its last scene
        bool drawn_over = false;
        // Guest memory has all the pixels of the image
        bool stored = false;
        // It has all that was drawn up to this scene, 0 if nothing was stored
        uint32_t stored_scene = 0;

        bool is_written() const {
            return overwritten || (tracking && tracking->written);
        }
    };

    // Something else than the scenes on the samples writes to the ones that share memory with surface
    void mark_samples_written(const SurfaceDesc &surface);
    // Whether guest memory has what the scenes drew between begin and end, or something newer
    bool has_pixels(Address begin, Address end) const;

    std::map<Address, Surface> surfaces;
    // The size of the largest one, none that starts further below an address can reach it
    uint32_t largest = 0;
    // Adds what the current scene drew to its image. Until then its textures get what was there before it.
    void finish_image();

    // The image the current scene draws to, 0 for none
    Address scene_image = 0;
    // The part of its color surface the current scene can draw to
    std::optional<SurfaceDesc> scene_color;
    bool scene_has_draws = false;
    uint32_t scene = 0;

    struct Samples {
        // Of the last scene that drew to them
        SurfaceDesc surface{};
        // By scenes that stored them to guest memory or not
        DrawnParts used;
        DrawnParts stored;
        Address end = 0;
        // The last scene before the last transfer to their memory, before their image lost them, or that stored another format
        uint32_t written_scene = 0;
        // The last scene that used them
        uint32_t scene = 0;
        SceGxmMultisampleMode multisample_mode = SCE_GXM_MULTISAMPLE_NONE;
        // The part of the host image with the samples that guest memory has, or gets once something reads them
        std::optional<SurfaceDesc> image;
        // Null if the memory can't be protected
        std::shared_ptr<SurfaceTracking> tracking;
        // By a transfer or another surface
        bool overwritten = false;
        // Guest memory has or gets the ones of the last scene that stored them
        bool in_memory = true;
        // By the scenes that stored them, for the ones that the image still has
        DrawnParts image_stored;

        bool is_written() const {
            return overwritten || (tracking && tracking->written);
        }
    };
    // Where the scene finds the samples it loads
    SamplesStart find_samples(const MemState &mem, const DepthStencilDesc &loaded, const DepthStencilDesc &drawn, std::array<bool, 2> in_memory) const;
    // Depth and stencil samples, which have different images
    std::array<std::map<Address, Samples>, 2> samples;
    // Of this kind, or of the kind of a surface
    auto &samples_of(this auto &self, SamplesKind kind) {
        return self.samples[std::to_underlying(kind)];
    }
    auto &samples_of(this auto &self, const SurfaceDesc &surface) {
        return self.samples_of(surface.has_depth() ? SamplesKind::Depth : SamplesKind::Stencil);
    }
    // The depth and stencil samples the current scene uses and loads, what it starts with, and whether it stores them
    DepthStencilDesc scene_samples;
    DepthStencilDesc scene_loaded;
    SamplesStart scene_start = SamplesStart::Background;
    bool scene_samples_stored = false;
    std::array<bool, 2> scene_samples_in_memory{};
    uint32_t largest_samples = 0;
};

// Finds the surfaces the CPU uses, by watching the memory of the ones that are not stored
class CpuReadWatch {
public:
    // Whether the scene that just ended must store the surface. Watches its memory if not.
    // With surface sync, every scene stores a surface the CPU has accessed. Only the first access waits, until the last
    // scene is in guest memory. Without it, no access waits and the next few scenes after a read are stored.
    bool should_store(State &state, MemState &mem, const SurfaceDesc &surface);
    // Watches for the next read of a surface that was stored
    void watch(State &state, MemState &mem, const SurfaceDesc &surface);

    // Asks the render thread to store the surface at address if its last scene was not. The result is ready once the
    // stores of the surface are done.
    std::future<void> request_store(MemState &mem, Address address);
    struct StoreRequest {
        MemState *mem;
        Address address;
        // Shared with the queued work, whatever happens to the thread that waits
        std::shared_ptr<std::promise<void>> done;
    };
    std::vector<StoreRequest> take_requests();

    // The surface at address if its last scene was not stored and must be now, since the CPU reads it
    std::optional<SurfaceDesc> take_skipped(Address address);
    // The same for the surfaces the CPU could no longer be seen to read once something else uses the memory between begin
    // and end: the ones there, and the ones whose protection ends with it
    std::vector<SurfaceDesc> take_skipped(MemState &mem, Address begin, Address end);
    // The same for the surfaces that a scene on another one overwrites only in part
    std::vector<SurfaceDesc> take_overwritten(MemState &mem, const SurfaceDesc &surface);
    // The same for the depth or stencil samples at address, and the surfaces whose protection ends with theirs
    std::vector<SurfaceDesc> take_samples(MemState &mem, Address address);

    void clear();

private:
    // What the fault handler tells about a surface
    struct Access {
        Address begin;
        std::atomic<Address> end;
        // The pages are still protected
        std::atomic<bool> armed{ false };
        // A read, or a write that waits for the surface to be stored
        std::atomic<bool> read{ false };
        // A write that doesn't wait, so a store would undo it
        std::atomic<bool> written{ false };
        // A thread waits for the surface to be stored, its request may still be to come
        std::atomic<bool> waited_for{ false };
        // The access was next to the surface, in one of its pages. It waits too, since the ones to the surface after
        // it don't fault.
        std::atomic<bool> outside{ false };
    };
    struct Surface {
        std::shared_ptr<Access> access;
        SurfaceDesc desc;
        // Its last scene was not stored, with surface sync
        bool skipped = false;
        Address protect_end;
        // Scenes since the pages were protected
        uint32_t scenes = 0;
        // How many scenes still store the surface, without surface sync
        uint32_t stores = 0;
    };

    Surface &get_surface(const SurfaceDesc &surface);
    // Takes the surface if its last scene was not stored and its memory still belongs to it
    static bool take_locked(MemState &mem, Surface &watched);
    void take_range_locked(MemState &mem, Address begin, Address end, std::vector<SurfaceDesc> &taken);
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
void store_overwritten_surfaces(State &state, MemState &mem, const SurfaceDesc &surface);

// Stores the depth or stencil samples at address if their last scene was not stored, before their image loses them
void store_skipped_samples(State &state, MemState &mem, Address address);

// The same when their image is about to lose them, so textures read them from memory from now on
void release_samples(State &state, MemState &mem, Address address, SamplesKind kind);

} // namespace renderer

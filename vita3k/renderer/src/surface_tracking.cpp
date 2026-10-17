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

#include <renderer/surface_tracking.h>

#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/texture_cache.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <util/align.h>

#include <algorithm>
#include <tuple>
#include <utility>

namespace renderer {

void track_surface(MemState &mem, const std::shared_ptr<SurfaceTracking> &tracking) {
    // A surface smaller than the pages it is in is protected with them
    const Address page = mem.host_page_size;
    const Address surface_end = tracking->begin + tracking->size;
    Address begin = align(tracking->begin, page);
    Address end = align_down(surface_end, page);
    if (begin >= end) {
        begin = align_down(tracking->begin, page);
        end = align(surface_end, page);
    }

    // Another protection can hold these pages too, and an access to its memory ends both. Then this one starts again,
    // unless the access was a write to its own pages, which would fault again.
    const ProtectResolveCallback resolve = [&mem, tracking, begin, end](Address addr, bool write) {
        if (!tracking->tracked && (!write || addr < begin || addr >= end))
            track_surface(mem, tracking);
    };

    tracking->tracked = true;
    add_protect(mem, begin, end - begin, MemPerm::ReadOnly, [tracking](Address addr, bool write) {
        tracking->tracked = false;
        const bool inside = addr >= tracking->begin && addr - tracking->begin < tracking->size;
        // The renderer writes stores, transfers and visibility results, see SurfaceWrites::mark_written() for those
        if (write && inside && !is_renderer_thread())
            tracking->written = true;
        return true; }, resolve);
}

void DrawnParts::add(const SurfaceDesc &part, uint32_t scene) {
    std::erase_if(parts, [&part](const Part &older) { return part.covers(older.desc); });
    parts.push_back({ part, scene });
}

uint32_t DrawnParts::last_scene(const SurfaceDesc &texture) const {
    uint32_t last = 0;
    for (const Part &part : parts) {
        if (part.scene > last && part.desc.overlaps(texture))
            last = part.scene;
    }
    return last;
}

bool DrawnParts::contains_since(const SurfaceDesc &texture, uint32_t scene) const {
    return std::ranges::any_of(parts, [&](const Part &part) { return part.scene >= scene && part.desc.covers(texture); });
}

bool DrawnParts::covered_since(const SurfaceDesc &surface, uint32_t scene) const {
    return std::ranges::all_of(parts, [&](const Part &part) { return part.scene <= scene || surface.covers(part.desc); });
}

bool DrawnParts::has_other_samples(const SurfaceDesc &surface) const {
    return std::ranges::any_of(parts, [&](const Part &part) { return part.desc.samples != surface.samples; });
}

std::optional<SurfaceDesc> DrawnParts::find_last(const SurfaceDesc &image, const SurfaceDesc &texture, uint32_t scene) const {
    std::optional<SurfaceDesc> last;
    for (const Part &part : parts) {
        if (part.scene >= scene && image.has_places_of(part.desc) && part.desc.covers(texture))
            last = part.desc;
    }
    return last;
}

bool SurfaceWrites::has_pixels(Address begin, Address end) const {
    for (auto it = surfaces.lower_bound(begin - std::min(begin, largest)); it != surfaces.end() && it->first < end; ++it) {
        if (begin < it->second.end && !it->second.stored && !it->second.is_written())
            return false;
    }
    return true;
}

void SurfaceWrites::next_scene(const std::optional<SurfaceDesc> &color) {
    finish_image();
    scene_color = color;
    scene_has_draws = false;
    scene_start = SamplesStart::Background;
    scene++;
}

void SurfaceWrites::end_samples() {
    for (const std::optional<SurfaceDesc> &surface : scene_samples) {
        if (!surface || !scene_has_draws)
            continue;
        Samples &tracked = samples_of(*surface)[surface->address];
        tracked.used.add(*surface, scene);
        if (scene_samples_stored && tracked.in_memory) {
            // The image can have the older samples of another format, only memory has the last ones for sure
            if (tracked.stored.has_other_samples(*surface))
                tracked.written_scene = scene;
            tracked.stored.add(*surface, scene);
        }
        tracked.end = std::max(tracked.end, surface->end());
        largest_samples = std::max(largest_samples, surface->end() - surface->address);
    }
    scene_samples = {};
}

void SurfaceWrites::finish_image() {
    if (scene_image) {
        Surface &surface = surfaces[scene_image];
        const SurfaceDesc &part = scene_color && scene_color->address == scene_image ? *scene_color : surface.image;
        surface.drawn.add(part, scene);
        // Without draws the image still has what was there before the scene
        if (scene_has_draws)
            surface.image_parts.add(part, scene);
    }
    scene_image = 0;
}

void SurfaceWrites::mark_samples_written(const SurfaceDesc &surface) {
    const Address first = surface.address - std::min(surface.address, largest_samples);
    for (auto &kind : samples) {
        for (auto it = kind.lower_bound(first); it != kind.end() && it->first < surface.end(); ++it) {
            Samples &other = it->second;
            const bool same = it->first == surface.address && surface.samples && &kind == &samples_of(surface);
            // Without them in memory the image is the only one that has its samples
            if (other.in_memory && other.image && !same && other.image->overlaps(surface))
                other.overwritten = true;
        }
    }
}

SamplesStart SurfaceWrites::find_samples(const MemState &mem, const DepthStencilDesc &loaded, const DepthStencilDesc &drawn, std::array<bool, 2> in_memory) const {
    if (!loaded[0] && !loaded[1])
        return SamplesStart::Background;

    bool in_image = loaded == drawn;
    bool image_stored = false;
    bool all_in_memory = true;
    std::optional<uint32_t> last_scene;
    for (size_t i = 0; i < loaded.size(); i++) {
        const std::optional<SurfaceDesc> &surface = loaded[i];
        if (!surface)
            continue;
        all_in_memory &= in_memory[i];
        const auto &kind = samples_of(*surface);
        const auto it = kind.find(surface->address);
        if (it == kind.end()) {
            in_image = false;
            continue;
        }
        const Samples &last = it->second;
        all_in_memory &= last.in_memory;
        image_stored |= last.image_stored.last_scene(*surface) != 0;
        in_image &= last.image && last.image->has_pixels_of(*surface) && last.image->samples == surface->samples && !last.is_written();
        // Depth and stencil that different scenes used last can be in different images
        in_image &= last_scene.value_or(last.scene) == last.scene;
        last_scene = last.scene;
    }
    if (!all_in_memory)
        return image_stored && loaded == drawn ? SamplesStart::Image : SamplesStart::Background;
    if (in_image)
        return SamplesStart::Image;

    for (const std::optional<SurfaceDesc> &surface : loaded) {
        if (!surface)
            continue;
        const uint32_t size = surface->end() - surface->address;
        if (!is_valid_addr_len(mem, surface->address, size))
            return SamplesStart::Background;
    }
    return SamplesStart::Memory;
}

SamplesStart SurfaceWrites::begin_samples(const State &state, MemState &mem, const DepthStencilDesc &loaded, const DepthStencilDesc &drawn, bool store, std::array<bool, 2> in_memory) {
    scene_samples = drawn;
    scene_loaded = loaded;
    scene_start = find_samples(mem, loaded, drawn, in_memory);
    scene_samples_stored = store;
    scene_samples_in_memory = in_memory;
    for (size_t i = 0; i < drawn.size(); i++) {
        const std::optional<SurfaceDesc> &surface = drawn[i];
        if (!surface || !store || !in_memory[i] || !state.can_protect_memory)
            continue;
        // What the CPU writes counts from here on, also without draws
        Samples &tracked = samples_of(*surface)[surface->address];
        if (!tracked.tracking) {
            tracked.tracking = std::make_shared<SurfaceTracking>();
            tracked.tracking->begin = surface->address;
            tracked.tracking->size = surface->end() - surface->address;
            track_surface(mem, tracked.tracking);
        }
    }
    return scene_start;
}

bool SurfaceWrites::has_samples_in_memory(Address address, SamplesKind kind) const {
    const auto &tracked = samples_of(kind);
    const auto it = tracked.find(address);
    return it == tracked.end() || it->second.in_memory;
}

SceGxmMultisampleMode SurfaceWrites::get_multisample_mode(Address address, SamplesKind kind) const {
    const auto &tracked = samples_of(kind);
    const auto it = tracked.find(address);
    return it == tracked.end() ? SCE_GXM_MULTISAMPLE_NONE : it->second.multisample_mode;
}

void SurfaceWrites::begin_draws(MemState &mem, SceGxmMultisampleMode multisample_mode) {
    scene_has_draws = true;
    // The memory can have changed since the scene started
    if (scene_start == SamplesStart::Image)
        scene_start = find_samples(mem, scene_loaded, scene_samples, scene_samples_in_memory);
    if (scene_color) {
        mark_samples_written(*scene_color);
        // The images of other surfaces don't get what it draws to their memory
        for (auto it = surfaces.lower_bound(scene_color->address - std::min(scene_color->address, largest)); it != surfaces.end() && it->first < scene_color->end(); ++it) {
            if (it->first != scene_color->address && it->second.image.overlaps(*scene_color))
                it->second.drawn_over = true;
        }
    }
    for (size_t i = 0; i < scene_samples.size(); i++) {
        const std::optional<SurfaceDesc> &surface = scene_samples[i];
        if (!surface)
            continue;
        const uint32_t size = surface->end() - surface->address;
        largest_samples = std::max(largest_samples, size);
        Samples &tracked = samples_of(*surface)[surface->address];
        tracked.surface = *surface;
        tracked.scene = scene;
        tracked.multisample_mode = multisample_mode;
        // The image doesn't have what was written to the memory before this scene
        if (tracked.is_written())
            tracked.written_scene = scene - 1;
        if (scene_start != SamplesStart::Image)
            tracked.image_stored = {};
        if (!scene_samples_stored) {
            // The scene changes the image, but not the memory
            tracked.image.reset();
            continue;
        }

        mark_samples_written(*surface);
        tracked.image_stored.add(*surface, scene);
        tracked.in_memory = scene_samples_in_memory[i];
        tracked.overwritten = false;
        // A smaller scene leaves the rest of the image as it is
        if (scene_start != SamplesStart::Image || !tracked.image)
            tracked.image = *surface;
        if (!tracked.tracking)
            continue;
        const uint32_t image_size = tracked.image->end() - surface->address;
        const bool resized = tracked.tracking->size.exchange(image_size) != image_size;
        if (tracked.tracking->written.exchange(false) || !tracked.tracking->tracked || resized)
            track_surface(mem, tracked.tracking);
    }
}

void SurfaceWrites::remove_samples(Address address, SamplesKind kind) {
    auto &tracked = samples_of(kind);
    const auto it = tracked.find(address);
    if (it == tracked.end())
        return;
    Samples &removed = it->second;
    removed.written_scene = scene - 1;
    // The current scene has its samples in the new image
    if (removed.scene != scene) {
        removed.image.reset();
        removed.image_stored = {};
    }
}

void SurfaceWrites::remove_image(Address address) {
    if (const auto it = surfaces.find(address); it != surfaces.end())
        it->second.has_image = false;
}

bool SurfaceWrites::loads_new_image(const SurfaceDesc &surface) const {
    const auto it = surfaces.find(surface.address);
    if (it == surfaces.end() || !it->second.has_image)
        return true;
    const SurfaceDesc &image = it->second.image;
    return image.base_format() == surface.base_format() && !image.has_pixels_of(surface);
}

// The samples that a texture of this format can read from an image, no value for none
static std::optional<SamplesKind> get_samples_kind(SceGxmTextureBaseFormat format) {
    switch (format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
        return SamplesKind::Depth;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        return SamplesKind::Stencil;
    default:
        return std::nullopt;
    }
}

// Reads the texture from the image of this depth or stencil, if its texels are at the places of the samples
static void set_samples(TextureSource &source, const SurfaceDesc &surface, const SurfaceDesc &texture) {
    const auto start = surface.find_start(texture);
    if (!start || texture.format != surface.format)
        return;
    (surface.has_depth() ? source.depth : source.stencil) = surface.address;
    std::tie(source.column, source.row) = *start;
}

TextureSource SurfaceWrites::find_source(const State &state, const SceGxmTexture &gxm_texture) const {
    const SurfaceDesc texture = describe_texture(gxm_texture);
    const std::optional<SamplesKind> kind = get_samples_kind(gxm::get_base_format(gxm::get_format(gxm_texture)));
    TextureSource source;
    if (state.disable_surface_sync) {
        for (auto it = surfaces.upper_bound(texture.address); it != surfaces.begin();) {
            const auto &[address, surface] = *--it;
            if (texture.address - address >= largest)
                break;
            if (surface.has_image) {
                // The image has to have all the rows, but for the ones that Persona 4 doesn't use of a texture that starts with it
                const auto start = surface.image.find_start(texture);
                if (start && !surface.is_written() && (address == texture.address || start->second + texture.height <= surface.image.height))
                    source.color = address;
                break;
            }
        }
        if (!kind)
            return source;

        const SurfaceDesc *last = nullptr;
        uint32_t last_scene = 0;
        const auto &tracked = samples_of(*kind);
        const Address first = texture.address - std::min(texture.address, largest_samples);
        for (auto it = tracked.lower_bound(first); it != tracked.end() && it->first <= texture.address; ++it) {
            // The image doesn't have the ones from before it was replaced
            if (const uint32_t used = it->second.used.last_scene(texture); used > std::max(last_scene, it->second.written_scene)) {
                last = &it->second.surface;
                last_scene = used;
            }
        }
        // Nothing drew them before the current scene, which can sample its own surface
        const std::optional<SurfaceDesc> &current = scene_samples[std::to_underlying(*kind)];
        if (!last && current && current->address <= texture.address && current->overlaps(texture))
            last = &*current;
        if (last)
            set_samples(source, *last, texture);
        return source;
    }

    const Address end = texture.end();
    const Surface *newest = nullptr;
    // The last scenes that drew any of the pixels to that surface, and to another one
    uint32_t newest_scene = 0;
    uint32_t other_scene = 0;
    for (auto it = surfaces.lower_bound(texture.address - std::min(texture.address, largest)); it != surfaces.end() && it->first < end; ++it) {
        const uint32_t drawn = it->second.drawn.last_scene(texture);
        if (drawn > newest_scene) {
            other_scene = newest_scene;
            newest_scene = drawn;
            newest = &it->second;
        } else {
            other_scene = std::max(other_scene, drawn);
        }
    }
    // Nothing drew them before the current scene, which can sample its own surface
    if (!newest && scene_image && surfaces.at(scene_image).image.overlaps(texture))
        newest = &surfaces.at(scene_image);

    // Persona 4 samples a texture from the start of a surface that has fewer rows, and only uses those
    SurfaceDesc used = texture;
    if (newest && other_scene == 0 && newest->image.address == texture.address) {
        used.width = std::min(used.width, newest->image.width);
        used.height = std::min(used.height, newest->image.height);
    }

    // The depth whose image the renderer looks at, the closest one that starts at or below the texture. Stencil is only
    // read from memory.
    const auto &[depths, stencils] = samples;
    const Address first = texture.address - std::min(texture.address, largest_samples);
    const Samples *closest = nullptr;
    // The last scenes that stored any of the pixels to those, and to other ones
    uint32_t closest_stored = 0;
    uint32_t other_stored = 0;
    for (auto it = stencils.lower_bound(first); it != stencils.end() && it->first < end; ++it)
        other_stored = std::max(other_stored, it->second.stored.last_scene(texture));
    for (auto it = depths.lower_bound(first); it != depths.end() && it->first < end; ++it) {
        if (!it->second.used.last_scene(texture))
            continue;
        const uint32_t stored = it->second.stored.last_scene(texture);
        if (it->first > texture.address) {
            other_stored = std::max(other_stored, stored);
            continue;
        }
        other_stored = std::max(other_stored, closest_stored);
        closest_stored = stored;
        closest = &it->second;
    }
    // Their image doesn't have what a transfer or the scenes of other samples or of color wrote, and can lose its own, until
    // later scenes draw over all of it.
    // Games sample depth that no scene stores too, which only the image has.
    const uint32_t replaced = closest ? std::max({ closest->written_scene, other_stored, closest_stored ? newest_scene : 0 }) : 0;
    const uint32_t samples_stored = std::max(closest_stored, other_stored);
    // A scene that doesn't store its samples leaves the stored ones in memory, and then the image doesn't have them
    const bool only_in_memory = closest && closest->in_memory && samples_stored && !(closest->image && closest->image->covers(texture));
    // Until the first draw the image doesn't have what the scene loads from memory, and never the one of another surface
    const bool in_scene = scene_samples[0] && scene_samples[0]->overlaps(texture);
    const bool loaded_from_memory = loads_samples() && (in_scene || (scene_loaded[0] && scene_loaded[0]->overlaps(texture)));
    const bool in_depth_image = closest && !loaded_from_memory && !closest->is_written() && !only_in_memory && closest->used.last_scene(texture) > newest_scene
        && (!replaced || closest->used.contains_since(texture, replaced + 1));
    if (kind == SamplesKind::Depth) {
        if (in_depth_image)
            set_samples(source, closest->surface, texture);
        else if (!newest && !samples_stored && in_scene && !loaded_from_memory)
            // Nothing drew them before the current scene here either
            set_samples(source, *scene_samples[0], texture);
    }
    // All of them are stored after the last color, but guest memory never gets them
    const bool stored_in_image = in_depth_image && closest->image_stored.contains_since(texture, newest_scene + 1);
    // The last pixels are depth or stencil, so no color image has them
    if (!newest || samples_stored > newest_scene || stored_in_image)
        return source;
    other_scene = std::max(other_scene, samples_stored);

    // Guest memory has the pixels of all the surfaces, the image doesn't have the ones drawn to another surface since
    const bool in_image = newest->has_image && !newest->is_written() && newest->image.contains(used)
        && (newest->loaded_scene >= other_scene || newest->drawn.contains_since(used, std::max(other_scene, newest->image_scene)));
    // Only guest memory has the bits where such a texture reads them
    if (in_image && !has_components_at_other_bits(newest->image.format, gxm::get_format(gxm_texture)))
        source.color = newest->image.address;
    return source;
}

SurfaceDesc SurfaceWrites::find_drawn(const SurfaceDesc &image, const SurfaceDesc &texture) const {
    std::optional<SurfaceDesc> drawn;
    if (image.samples) {
        // What the scenes up to written_scene drew is gone. A scene only loads the samples that it can draw to.
        const auto &tracked = samples_of(image);
        if (const auto it = tracked.find(image.address); it != tracked.end())
            drawn = it->second.used.find_last(image, texture, it->second.written_scene + 1);
    } else if (const auto it = surfaces.find(image.address); it != surfaces.end()) {
        drawn = it->second.image_parts.find_last(image, texture, 0);
    }
    if (drawn)
        return *drawn;

    // Nothing drew them before the current scene, which can sample its own surface
    const std::optional<SurfaceDesc> &own = image.samples ? scene_samples[image.has_depth() ? 0 : 1] : scene_color;
    return own && image.has_places_of(*own) && own->covers(texture) ? *own : image;
}

bool SurfaceWrites::begin_scene(State &state, MemState &mem, const SurfaceDesc &image, bool is_new) {
    if (image.address == scene_image && !is_new)
        return false;
    if (image.address != scene_image)
        finish_image();
    scene_image = image.address;

    const Address end = image.end();
    const uint32_t size = end - image.address;
    // Without the pixels of the last scene in guest memory, a write can't be told from the older ones around it
    bool load = is_new && has_pixels(image.address, end);
    Surface &tracked = surfaces[image.address];
    if (!is_new) {
        // Without surface sync memory doesn't get what the other scenes drew
        const bool has_other_pixels = tracked.is_written() || (tracked.drawn_over && !state.disable_surface_sync);
        load = tracked.stored && (has_other_pixels || !tracked.image.has_pixels_of(image));
    }
    // A surface can be larger than the memory the game has for it, or in blocks that are apart on the host
    if (load)
        load = is_valid_addr_len(mem, image.address, size) && host_run_len(mem, image.address, size) == size;
    if (load)
        finish_writes_to(state, mem, image.address, end);

    tracked.stored = false;
    tracked.overwritten = false;
    tracked.drawn_over = false;
    // An image that got more rows or columns doesn't have what is in memory there
    if (is_new || !tracked.image.has_pixels_of(image))
        tracked.loaded_scene = 0;
    tracked.image = image;
    tracked.has_image = true;
    if (is_new) {
        tracked.image_scene = scene;
        tracked.image_parts = {};
    }
    tracked.end = end;
    largest = std::max(largest, size);
    if (state.can_protect_memory) {
        // Queued stores and fills protect the memory again with the same object, so it stays when the size changes
        if (!tracked.tracking) {
            tracked.tracking = std::make_shared<SurfaceTracking>();
            tracked.tracking->begin = image.address;
        }
        const bool resized = tracked.tracking->size.exchange(size) != size;
        if (tracked.tracking->written.exchange(false) || !tracked.tracking->tracked || is_new || resized)
            track_surface(mem, tracked.tracking);
    }
    return load;
}

void SurfaceWrites::mark_loaded(Address address) {
    Surface &surface = surfaces[address];
    // The current scene comes after what is in guest memory
    surface.loaded_scene = scene - 1;
    surface.image_parts.add(surface.image, surface.loaded_scene);
}

void SurfaceWrites::mark_written(Address begin, Address end, Address filled) {
    for (auto it = surfaces.lower_bound(begin - std::min(begin, largest)); it != surfaces.end() && it->first < end; ++it) {
        if (begin < it->second.end && it->first != filled)
            it->second.overwritten = true;
    }
    for (auto &kind : samples) {
        for (auto it = kind.lower_bound(begin - std::min(begin, largest_samples)); it != kind.end() && it->first < end; ++it) {
            Samples &tracked = it->second;
            if (begin < tracked.end)
                tracked.written_scene = scene;
            if (tracked.image && begin < tracked.image->end())
                tracked.overwritten = true;
        }
    }
}

void SurfaceWrites::mark_samples_stored(const SurfaceDesc &surface) {
    // The color surfaces in the same memory are older
    for (auto it = surfaces.lower_bound(surface.address - std::min(surface.address, largest)); it != surfaces.end() && it->first < surface.end(); ++it) {
        Surface &color = it->second;
        if (surface.address >= color.end)
            continue;
        color.overwritten = true;
        if (surface.address <= it->first && color.end <= surface.end()) {
            // Nothing of the image is left, so its next scene starts from the samples
            color.stored = true;
            color.stored_scene = scene;
        }
    }
}

void SurfaceWrites::mark_stored(const SurfaceDesc &surface) {
    for (auto it = surfaces.lower_bound(surface.address); it != surfaces.end() && it->first < surface.end(); ++it) {
        Surface &other = it->second;
        const bool covered = surface.covers(other.image);
        if (it->first == surface.address) {
            // The rest of the image is in memory too, unless an earlier scene drew there and was not stored
            other.stored = covered || other.drawn.covered_since(surface, other.stored_scene);
        } else if (covered) {
            other.stored = other.overwritten = true;
        }
        if (other.stored)
            other.stored_scene = scene;
    }
}

std::shared_ptr<SurfaceTracking> SurfaceWrites::get_tracking(Address address) const {
    const auto it = surfaces.find(address);
    return it == surfaces.end() ? nullptr : it->second.tracking;
}

std::shared_ptr<SurfaceTracking> SurfaceWrites::get_samples_tracking(const SurfaceDesc &surface) const {
    const auto &kind = samples_of(surface);
    const auto it = kind.find(surface.address);
    return it == kind.end() ? nullptr : it->second.tracking;
}

void SurfaceWrites::clear() {
    surfaces.clear();
    for (auto &kind : samples)
        kind.clear();
    largest = largest_samples = 0;
    scene_image = 0;
    scene_color.reset();
    scene_samples = scene_loaded = {};
}

// How many scenes store a surface after the CPU read it
static constexpr uint32_t STORES_AFTER_READ = 8;
// Memory that was freed and allocated again is no longer protected, so protect it again after this many scenes
static constexpr uint32_t SCENES_BEFORE_REARM = 3600;

CpuReadWatch::Surface &CpuReadWatch::get_surface(const SurfaceDesc &surface) {
    Surface &watched = surfaces[surface.address];
    if (!watched.access) {
        watched.access = std::make_shared<Access>();
        watched.access->begin = surface.address;
        watched.desc = surface;
        watched.protect_end = surface.address;
    }
    return watched;
}

void CpuReadWatch::watch_locked(State &state, MemState &mem, Surface &watched) {
    const Address begin = watched.desc.address;
    const Address end = watched.desc.end();
    // The partial pages at both ends are watched too
    const Address protect_begin = align_down(begin, mem.host_page_size);
    const Address protect_end = align(end, mem.host_page_size);

    // The surface may have shrunk since the pages were protected
    watched.access->end = end;
    if (watched.access->armed && watched.protect_end >= protect_end && is_protecting_reads(mem, protect_begin) && ++watched.scenes < SCENES_BEFORE_REARM)
        return;

    // What the scene drew is still only in the host image. Copy it to guest memory before the CPU uses that memory.
    const ProtectResolveCallback copy_to_guest = [&state, &mem, begin, access = watched.access](Address, bool) {
        if (access->waited_for)
            sync_surface_for_cpu_read(state, mem, begin);
    };

    watched.scenes = 0;
    watched.protect_end = protect_end;
    watched.access->armed = true;
    add_protect(mem, protect_begin, protect_end - protect_begin, MemPerm::None, [&state, access = watched.access](Address addr, bool write) {
        const bool waits = !state.disable_surface_sync && can_wait_for_renderer(state);
        if (addr < access->begin || addr >= access->end)
            access->outside = true;
        else if (!write || waits)
            access->read = true;
        else if (!is_renderer_thread())
            access->written = true;
        if (waits)
            access->waited_for = true;
        // Last, take_skipped() looks at the others once this is false
        access->armed = false;
        return true; }, copy_to_guest);
}

bool CpuReadWatch::should_store(State &state, MemState &mem, const SurfaceDesc &surface) {
    // Nothing tells which surfaces the CPU uses
    if (!state.can_protect_memory)
        return !state.disable_surface_sync;

    const std::lock_guard<std::mutex> lock(mutex);
    Surface &watched = get_surface(surface);
    Access &access = *watched.access;

    if (!state.disable_surface_sync) {
        // Another surface in the same memory, which the CPU may not use
        if (watched.desc != surface) {
            watched.desc = surface;
            access.read = access.written = access.outside = false;
        }
        // The scene replaced the pixels of the surfaces inside this one, a later store of them would undo it
        for (auto it = surfaces.lower_bound(surface.address); it != surfaces.end() && it->first < surface.end(); ++it) {
            if (surface.covers(it->second.desc))
                it->second.skipped = false;
        }
        // An access next to the surface ends the watch, and more may follow
        watched.skipped = !access.outside && !access.read && !access.written;
        if (watched.skipped) {
            // Queued work that writes there would end it too and leave older pixels in memory
            const auto [begin, end] = get_protected_range(mem, surface.address, surface.end());
            watched.skipped = !state.completions.overlaps(begin, end);
        }
        if (watched.skipped)
            watch_locked(state, mem, watched);
        return !watched.skipped;
    }

    watched.desc = surface;
    watched.skipped = false;
    if (access.read.exchange(false))
        watched.stores = STORES_AFTER_READ;
    // The watch is gone until the next store, the CPU may read the surface meanwhile
    if (access.outside.exchange(false))
        return true;
    // The memory may hold something else later, so stop once the CPU no longer reads what was stored
    if (watched.stores > 0) {
        watched.stores--;
        return true;
    }

    watch_locked(state, mem, watched);
    return false;
}

void CpuReadWatch::watch(State &state, MemState &mem, const SurfaceDesc &surface) {
    const std::lock_guard<std::mutex> lock(mutex);
    Surface &watched = get_surface(surface);
    watched.desc = surface;
    watch_locked(state, mem, watched);
}

std::future<void> CpuReadWatch::request_store(MemState &mem, Address address) {
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> result = done->get_future();
    const std::lock_guard<std::mutex> lock(mutex);
    requests.push_back({ &mem, address, std::move(done) });
    return result;
}

std::vector<CpuReadWatch::StoreRequest> CpuReadWatch::take_requests() {
    const std::lock_guard<std::mutex> lock(mutex);
    return std::exchange(requests, {});
}

std::optional<SurfaceDesc> CpuReadWatch::take_skipped(Address address) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = surfaces.find(address);
    if (it == surfaces.end())
        return std::nullopt;
    it->second.access->waited_for = false;
    // A store would undo what the CPU wrote since the scene
    if (!it->second.skipped || it->second.access->written)
        return std::nullopt;
    it->second.skipped = false;
    return it->second.desc;
}

bool CpuReadWatch::take_locked(MemState &mem, Surface &watched) {
    if (!watched.skipped)
        return false;
    // Without the protection the memory may have been written to or freed since the scene, unless a thread still waits to
    // read it
    Access &access = *watched.access;
    if (!(access.armed && is_protecting_reads(mem, watched.desc.address)) && !(access.waited_for && !access.written))
        return false;
    watched.skipped = false;
    // The next scenes are stored too
    access.read = true;
    return true;
}

void CpuReadWatch::take_range_locked(MemState &mem, Address begin, Address end, std::vector<SurfaceDesc> &taken) {
    if (std::ranges::none_of(surfaces, [](const auto &entry) { return entry.second.skipped; }))
        return;
    const auto [first, last] = get_protected_range(mem, begin, end);
    for (auto &[address, watched] : surfaces) {
        if (address >= last)
            break;
        if (first < watched.desc.end() && take_locked(mem, watched))
            taken.push_back(watched.desc);
    }
}

std::vector<SurfaceDesc> CpuReadWatch::take_skipped(MemState &mem, Address begin, Address end) {
    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<SurfaceDesc> taken;
    take_range_locked(mem, begin, end, taken);
    return taken;
}

std::vector<SurfaceDesc> CpuReadWatch::take_overwritten(MemState &mem, const SurfaceDesc &surface) {
    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<SurfaceDesc> taken;
    for (auto &[address, watched] : surfaces) {
        if (address >= surface.end())
            break;
        if (surface.address < watched.desc.end() && !surface.covers(watched.desc) && take_locked(mem, watched))
            taken.push_back(watched.desc);
    }
    // Their stores end the protection of others
    const size_t overwritten = taken.size();
    for (size_t i = 0; i < overwritten; i++) {
        const Address begin = taken[i].address;
        const Address end = taken[i].end();
        take_range_locked(mem, begin, end, taken);
    }
    return taken;
}

std::vector<SurfaceDesc> CpuReadWatch::take_samples(MemState &mem, Address address) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = surfaces.find(address);
    if (it == surfaces.end() || !it->second.desc.samples || !take_locked(mem, it->second))
        return {};
    std::vector<SurfaceDesc> taken{ it->second.desc };
    // Their store ends the protection of others
    take_range_locked(mem, address, it->second.desc.end(), taken);
    return taken;
}

void CpuReadWatch::clear() {
    const std::lock_guard<std::mutex> lock(mutex);
    surfaces.clear();
    requests.clear();
}

void run_cpu_reads(State &state) {
    for (const auto &process : state.all_surface_states()) {
        for (const CpuReadWatch::StoreRequest &request : process->cpu_read_watch.take_requests()) {
            if (const std::optional<SurfaceDesc> surface = process->cpu_read_watch.take_skipped(request.address))
                state.store_surface(*request.mem, *surface);

            if (state.completions.overlaps(request.address, request.address + 1)) {
                state.completions.push(HostWork{ [done = request.done]() {
                    done->set_value();
                } });
            } else {
                request.done->set_value();
            }
        }
    }
}

std::pair<Address, Address> store_skipped_surfaces(State &state, MemState &mem, Address begin, Address end) {
    // The memory of a surface with a pending read is no longer protected
    run_cpu_reads(state);
    // All of them are taken before the first store, which can end the protection of the others
    for (const SurfaceDesc &surface : state.surface_state(mem)->cpu_read_watch.take_skipped(mem, begin, end)) {
        state.store_surface(mem, surface);
        begin = std::min(begin, surface.address);
        end = std::max(end, surface.end());
    }
    return { begin, end };
}

void finish_writes_to(State &state, MemState &mem, Address begin, Address end) {
    const auto [stored_begin, stored_end] = store_skipped_surfaces(state, mem, begin, end);
    const std::optional<uint32_t> position = state.completions.find_write_to(stored_begin, stored_end);
    if (!position)
        return;
    // Only one of them does something, depending on whether the queue has a thread
    state.completions.run(state, mem, true);
    state.completions.finish(*position);
    state.get_texture_cache()->invalidate_hashes();
}

void store_overwritten_surfaces(State &state, MemState &mem, const SurfaceDesc &surface) {
    // The memory of a surface with a pending read is no longer protected
    run_cpu_reads(state);
    for (const SurfaceDesc &overwritten : state.surface_state(mem)->cpu_read_watch.take_overwritten(mem, surface))
        state.store_surface(mem, overwritten);
}

void store_skipped_samples(State &state, MemState &mem, Address address) {
    // The memory of samples with a pending read is no longer protected
    run_cpu_reads(state);
    for (const SurfaceDesc &surface : state.surface_state(mem)->cpu_read_watch.take_samples(mem, address))
        state.store_surface(mem, surface);
}

void release_samples(State &state, MemState &mem, Address address, SamplesKind kind) {
    store_skipped_samples(state, mem, address);
    state.surface_state(mem)->surface_writes.remove_samples(address, kind);
}

} // namespace renderer

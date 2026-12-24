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
        // The renderer writes stores and transfers, see SurfaceWrites::mark_written() for those
        if (write && inside && !is_renderer_thread())
            tracking->written = true;
        return true; }, resolve);
}

void DrawnParts::add(const ColorSurfaceDesc &part, uint32_t scene) {
    remove_covered(part);
    parts.push_back({ part, scene });
}

void DrawnParts::remove_covered(const ColorSurfaceDesc &memory) {
    std::erase_if(parts, [&memory](const Part &part) { return memory.covers(part.desc); });
}

uint32_t DrawnParts::last_scene(const ColorSurfaceDesc &texture) const {
    uint32_t last = 0;
    for (const Part &part : parts) {
        if (part.scene > last && part.desc.overlaps(texture))
            last = part.scene;
    }
    return last;
}

bool DrawnParts::contains_since(const ColorSurfaceDesc &texture, uint32_t scene) const {
    const auto is_covered = [&](const ColorSurfaceDesc &surface) {
        return std::ranges::any_of(parts, [&](const Part &part) { return part.scene >= scene && part.desc.covers(surface); });
    };
    if (is_covered(texture))
        return true;
    if (parts.size() < 2 || texture.layout != layout::Type::Linear)
        return false;

    // Transfers can write the rows of a surface in several steps
    ColorSurfaceDesc row = texture;
    row.height = 1;
    for (uint32_t y = 0; y < texture.height; y++) {
        if (!is_covered(row))
            return false;
        row.address += texture.stride * (gxm::bits_per_pixel(gxm::get_base_format(texture.format)) / 8);
    }
    return true;
}

bool DrawnParts::covered_since(const ColorSurfaceDesc &surface, uint32_t scene) const {
    return std::ranges::all_of(parts, [&](const Part &part) { return part.scene <= scene || surface.covers(part.desc); });
}

bool SurfaceWrites::has_pixels(Address begin, Address end) const {
    for (auto it = surfaces.lower_bound(begin - std::min(begin, largest)); it != surfaces.end() && it->first < end; ++it) {
        if (begin < it->second.end && !it->second.stored && !it->second.is_written())
            return false;
    }
    return true;
}

void SurfaceWrites::next_scene(const std::optional<ColorSurfaceDesc> &color) {
    finish_image();
    finish_samples();
    scene_color = color;
    scene++;
}

void SurfaceWrites::finish_samples() {
    for (std::optional<ColorSurfaceDesc> &surface : scene_samples) {
        if (!surface)
            continue;
        Samples &tracked = samples[surface->address];
        tracked.used.add(*surface, scene);
        if (scene_samples_stored)
            tracked.stored.add(*surface, scene);
        tracked.transfers.remove_covered(*surface);
        largest_samples = std::max(largest_samples, surface->end() - surface->address);
        surface.reset();
    }
}

void SurfaceWrites::finish_image() {
    if (scene_image) {
        Surface &surface = surfaces[scene_image];
        surface.drawn.add(scene_color && scene_color->address == scene_image ? *scene_color : surface.image, scene);
    }
    scene_image = 0;
}

void SurfaceWrites::use_samples(const std::optional<ColorSurfaceDesc> &depth, const std::optional<ColorSurfaceDesc> &stencil, bool stored) {
    scene_samples = { depth, stencil };
    scene_samples_stored = stored;
}

void SurfaceWrites::overwrite_samples(const ColorSurfaceDesc &memory) {
    // The last scene ended before the transfer
    finish_samples();
    for (auto it = samples.lower_bound(memory.address - std::min(memory.address, largest_samples)); it != samples.end() && it->first < memory.end(); ++it) {
        Samples &tracked = it->second;
        tracked.used.remove_covered(memory);
        tracked.stored.remove_covered(memory);
        if (tracked.used.last_scene(memory))
            tracked.transfers.add(memory, scene);
    }
}

void SurfaceWrites::remove_image(Address address) {
    if (const auto it = surfaces.find(address); it != surfaces.end())
        it->second.has_image = false;
}

TextureSource SurfaceWrites::find_source(const State &state, const ColorSurfaceDesc &texture) const {
    if (state.disable_surface_sync) {
        for (auto it = surfaces.upper_bound(texture.address); it != surfaces.begin();) {
            const auto &[address, surface] = *--it;
            if (texture.address - address >= largest)
                break;
            if (surface.has_image)
                return { (texture.address < surface.end && !surface.is_written()) ? address : 0 };
        }
        return {};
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
    ColorSurfaceDesc used = texture;
    if (newest && other_scene == 0 && newest->image.address == texture.address) {
        used.width = std::min(used.width, newest->image.width);
        used.height = std::min(used.height, newest->image.height);
    }

    // Games sample depth that no scene stores too, which only the depth stencil image has
    bool depth_stencil = false;
    for (auto it = samples.lower_bound(texture.address - std::min(texture.address, largest_samples)); it != samples.end() && it->first < end; ++it) {
        const Samples &tracked = it->second;
        const uint32_t last_used = tracked.used.last_scene(texture);
        if (tracked.transfers.contains_since(texture, last_used))
            continue;
        const uint32_t stored = tracked.stored.last_scene(texture);
        // The last pixels are depth or stencil, so no color image has them
        if (stored > newest_scene)
            return {};
        other_scene = std::max(other_scene, stored);
        depth_stencil |= last_used > newest_scene;
    }
    if (!newest) {
        // Nothing drew them before the current scene here either
        for (const std::optional<ColorSurfaceDesc> &surface : scene_samples)
            depth_stencil |= surface && surface->overlaps(texture);
        return { 0, depth_stencil };
    }

    // Guest memory has the pixels of all the surfaces, the image doesn't have the ones drawn to another surface since
    const bool in_image = newest->has_image && !newest->is_written() && newest->image.contains(used)
        && (newest->loaded_scene >= other_scene || newest->drawn.contains_since(used, std::max(other_scene, newest->image_scene)));
    return { in_image ? newest->image.address : 0, depth_stencil };
}

bool SurfaceWrites::begin_scene(State &state, MemState &mem, const ColorSurfaceDesc &image, bool is_new) {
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
    if (!is_new)
        load = tracked.stored && (tracked.is_written() || !tracked.image.has_pixels_of(image));
    // A surface can be larger than the memory the game has for it, or in blocks that are apart on the host
    if (load)
        load = is_valid_addr_len(mem, image.address, size) && host_run_len(mem, image.address, size) == size;
    if (load)
        finish_writes_to(state, mem, image.address, end);

    tracked.stored = false;
    tracked.overwritten = false;
    // An image that got more rows or columns doesn't have what is in memory there
    if (is_new || !tracked.image.has_pixels_of(image))
        tracked.loaded_scene = 0;
    tracked.image = image;
    tracked.has_image = true;
    if (is_new)
        tracked.image_scene = scene;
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
    // The current scene comes after what is in guest memory
    surfaces[address].loaded_scene = scene - 1;
}

void SurfaceWrites::mark_written(Address begin, Address end, Address filled) {
    for (auto it = surfaces.lower_bound(begin - std::min(begin, largest)); it != surfaces.end() && it->first < end; ++it) {
        if (begin < it->second.end && it->first != filled)
            it->second.overwritten = true;
    }
}

void SurfaceWrites::mark_stored(const ColorSurfaceDesc &surface) {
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

void SurfaceWrites::clear() {
    surfaces.clear();
    samples.clear();
    largest = largest_samples = 0;
    scene_image = 0;
    scene_color.reset();
    scene_samples = {};
}

// How many scenes store a surface after the CPU read it
static constexpr uint32_t STORES_AFTER_READ = 8;
// Memory that was freed and allocated again is no longer protected, so protect it again after this many scenes
static constexpr uint32_t SCENES_BEFORE_REARM = 3600;

CpuReadWatch::Surface &CpuReadWatch::get_surface(const ColorSurfaceDesc &surface) {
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

    // A write never waits, the thread may hold a lock the renderer needs. The setting can change before the access.
    const ProtectResolveCallback resolve = [&state, begin, access = watched.access](Address, bool write) {
        if (!write && access->waited_for)
            sync_surface_for_cpu_read(state, begin);
    };

    watched.scenes = 0;
    watched.protect_end = protect_end;
    watched.access->armed = true;
    add_protect(mem, protect_begin, protect_end - protect_begin, MemPerm::None, [&state, access = watched.access](Address addr, bool write) {
        if (addr < access->begin || addr >= access->end)
            access->outside = true;
        else if (write)
            access->written = true;
        else
            access->read = true;
        if (!write && !state.disable_surface_sync && can_wait_for_renderer(state))
            access->waited_for = true;
        // Last, take_skipped() looks at the others once this is false
        access->armed = false;
        return true; }, resolve);
}

bool CpuReadWatch::should_store(State &state, MemState &mem, const ColorSurfaceDesc &surface) {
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

void CpuReadWatch::watch(State &state, MemState &mem, const ColorSurfaceDesc &surface) {
    const std::lock_guard<std::mutex> lock(mutex);
    Surface &watched = get_surface(surface);
    watched.desc = surface;
    watch_locked(state, mem, watched);
}

std::future<void> CpuReadWatch::request_store(Address address) {
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> result = done->get_future();
    const std::lock_guard<std::mutex> lock(mutex);
    requests.push_back({ address, std::move(done) });
    return result;
}

std::vector<CpuReadWatch::StoreRequest> CpuReadWatch::take_requests() {
    const std::lock_guard<std::mutex> lock(mutex);
    return std::exchange(requests, {});
}

std::optional<ColorSurfaceDesc> CpuReadWatch::take_skipped(Address address) {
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

void CpuReadWatch::take_range_locked(MemState &mem, Address begin, Address end, std::vector<ColorSurfaceDesc> &taken) {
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

std::vector<ColorSurfaceDesc> CpuReadWatch::take_skipped(MemState &mem, Address begin, Address end) {
    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<ColorSurfaceDesc> taken;
    take_range_locked(mem, begin, end, taken);
    return taken;
}

std::vector<ColorSurfaceDesc> CpuReadWatch::take_overwritten(MemState &mem, const ColorSurfaceDesc &surface) {
    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<ColorSurfaceDesc> taken;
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

void CpuReadWatch::clear() {
    const std::lock_guard<std::mutex> lock(mutex);
    surfaces.clear();
    requests.clear();
}

void run_cpu_reads(State &state) {
    for (const CpuReadWatch::StoreRequest &request : state.cpu_read_watch.take_requests()) {
        if (const std::optional<ColorSurfaceDesc> surface = state.cpu_read_watch.take_skipped(request.address))
            state.store_surface(*surface);

        if (state.completions.overlaps(request.address, request.address + 1)) {
            state.completions.push(HostWork{ [done = request.done]() {
                done->set_value();
            } });
        } else {
            request.done->set_value();
        }
    }
}

std::pair<Address, Address> store_skipped_surfaces(State &state, MemState &mem, Address begin, Address end) {
    // The memory of a surface with a pending read is no longer protected
    run_cpu_reads(state);
    // All of them are taken before the first store, which can end the protection of the others
    for (const ColorSurfaceDesc &surface : state.cpu_read_watch.take_skipped(mem, begin, end)) {
        state.store_surface(surface);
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

void store_overwritten_surfaces(State &state, MemState &mem, const ColorSurfaceDesc &surface) {
    // The memory of a surface with a pending read is no longer protected
    run_cpu_reads(state);
    for (const ColorSurfaceDesc &overwritten : state.cpu_read_watch.take_overwritten(mem, surface))
        state.store_surface(overwritten);
}

} // namespace renderer

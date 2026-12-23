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

#include <mem/functions.h>
#include <util/align.h>

#include <algorithm>

#include <utility>

namespace renderer {

void track_surface(MemState &mem, const std::shared_ptr<SurfaceTracking> &tracking) {
    // A surface smaller than the pages it is in is protected with them
    const Address page = mem.host_page_size;
    Address begin = align(tracking->begin, page);
    Address end = align_down(tracking->begin + tracking->size, page);
    if (begin >= end) {
        begin = align_down(tracking->begin, page);
        end = align(tracking->begin + tracking->size, page);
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

void SurfaceWrites::begin_scene(State &state, MemState &mem, const ColorSurfaceDesc &surface, bool is_new) {
    Surface &tracked = surfaces[surface.address];
    tracked.written_by_transfer = false;
    // A smaller surface leaves the rest of the image as it is
    if (is_new || surface.end() > tracked.end) {
        tracked.end = surface.end();
        tracked.tracking = nullptr;
        largest = std::max(largest, tracked.end - surface.address);
    }
    if (!state.can_protect_memory)
        return;

    if (!tracked.tracking) {
        tracked.tracking = std::make_shared<SurfaceTracking>();
        tracked.tracking->begin = surface.address;
        tracked.tracking->size = tracked.end - surface.address;
    }
    if (tracked.tracking->written.exchange(false) || !tracked.tracking->tracked)
        track_surface(mem, tracked.tracking);
}

void SurfaceWrites::mark_written(Address begin, Address end, Address filled) {
    for (auto it = surfaces.lower_bound(begin - std::min(begin, largest)); it != surfaces.end() && it->first < end; ++it) {
        if (begin < it->second.end && it->first != filled)
            it->second.written_by_transfer = true;
    }
}

bool SurfaceWrites::is_written(Address address) const {
    const auto it = surfaces.find(address);
    return it != surfaces.end() && it->second.is_written();
}

std::shared_ptr<SurfaceTracking> SurfaceWrites::get_tracking(Address address) const {
    const auto it = surfaces.find(address);
    return it == surfaces.end() ? nullptr : it->second.tracking;
}

void SurfaceWrites::clear() {
    surfaces.clear();
    largest = 0;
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

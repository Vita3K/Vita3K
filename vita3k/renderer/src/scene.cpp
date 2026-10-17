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

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

#include <gxm/types.h>
#include <mem/functions.h>
#include <renderer/color_store.h>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/state.h>
#include <renderer/surface_tracking.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/types.h>

#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>

#include <config/state.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#define DEBUG_FRAMEBUFFER 1

#if DEBUG_FRAMEBUFFER
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#endif

namespace renderer {
template <typename T>
static T read_payload(const Command &cmd, const size_t offset) {
    T value;
    memcpy(&value, cmd.data + offset, sizeof(T));
    return value;
}

void destroy_command_payload(Command &cmd) {
    switch (cmd.opcode) {
    case CommandOpcode::SetContext: {
        auto *color_surface = reinterpret_cast<SceGxmColorSurface **>(&cmd.data[sizeof(RenderTarget *)]);
        auto *depth_stencil_surface = reinterpret_cast<SceGxmDepthStencilSurface **>(&cmd.data[sizeof(RenderTarget *) + sizeof(SceGxmColorSurface *)]);
        auto *load_surface = depth_stencil_surface + 1;
        delete *color_surface;
        delete *depth_stencil_surface;
        delete *load_surface;
        break;
    }

    case CommandOpcode::SetScreenFilter:
        delete read_payload<std::string *>(cmd, 0);
        break;

    case CommandOpcode::DestroySyncObject:
        delete read_payload<std::function<void()> *>(cmd, 0);
        break;

    case CommandOpcode::TransferCopy:
        delete[] read_payload<SceGxmTransferImage *>(cmd, 2 * sizeof(uint32_t) + sizeof(SceGxmTransferColorKeyMode));
        break;

    case CommandOpcode::TransferDownscale:
        delete read_payload<SceGxmTransferImage *>(cmd, 0);
        delete read_payload<SceGxmTransferImage *>(cmd, sizeof(SceGxmTransferImage *));
        break;

    case CommandOpcode::TransferFill:
        delete read_payload<SceGxmTransferImage *>(cmd, sizeof(uint32_t));
        break;

    default:
        break;
    }
}

uint32_t Context::get_surface_scale() const {
    return current_render_target->multisample_mode && !record.color_surface.downscale ? 2 : 1;
}

std::pair<uint32_t, uint32_t> Context::get_drawn_size() const {
    uint32_t width = (valid_region.xMax + 1) * get_surface_scale();
    uint32_t height = (valid_region.yMax + 1) * get_surface_scale();
    // The color surface can be smaller than the render target
    if (const SceGxmColorSurface &surface = record.color_surface; surface.data) {
        width = std::min<uint32_t>(width, surface.width);
        height = std::min<uint32_t>(height, surface.height);
    }
    return { width, height };
}

// The depth and stencil samples of these pixels
static std::pair<uint32_t, uint32_t> get_samples(const Context &context) {
    const SceGxmMultisampleMode multisample_mode = context.current_render_target->multisample_mode;
    const uint32_t samples_x = multisample_mode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1;
    const uint32_t samples_y = multisample_mode == SCE_GXM_MULTISAMPLE_NONE ? 1 : 2;
    // With 2x, only scenes without a color surface have a scale of 2, so their width is even
    const uint32_t scale = context.get_surface_scale();
    const auto [width, height] = context.get_drawn_size();
    return { width * samples_x / scale, height * samples_y / scale };
}

// The part of the color surface a scene can draw to
static SurfaceDesc describe_drawn_surface(const Context &context) {
    SurfaceDesc surface = describe_color_surface(context.record.color_surface);
    const auto [width, height] = context.get_drawn_size();
    if (surface.layout != layout::Type::Swizzled) {
        surface.width = width;
        surface.height = height;
    } else if (width < surface.width || height < surface.height) {
        surface.drawn_width = width;
        surface.drawn_height = height;
    }
    return surface;
}

COMMAND(handle_set_context) {
    TRACY_FUNC_COMMANDS(handle_set_context);
    RenderTarget *rt = helper.pop<RenderTarget *>();
    const SceGxmColorSurface *color_surface = helper.pop<SceGxmColorSurface *>();
    const SceGxmDepthStencilSurface *depth_stencil_surface = helper.pop<SceGxmDepthStencilSurface *>();
    const SceGxmDepthStencilSurface *load_surface = helper.pop<SceGxmDepthStencilSurface *>();

    render_context->current_render_target = rt;
    // It is made of whole tiles
    const SceGxmValidRegion region = helper.pop<SceGxmValidRegion>();
    render_context->valid_region.xMax = std::min<uint32_t>(region.xMax | (layout::TILE_SIZE - 1), rt->guest_width - 1);
    render_context->valid_region.yMax = std::min<uint32_t>(region.yMax | (layout::TILE_SIZE - 1), rt->guest_height - 1);

    if (color_surface && !color_surface->disabled) {
        render_context->record.color_surface = *color_surface;
        const SurfaceDesc surface = describe_color_surface(*color_surface);
        // A new image is loaded from memory, so the last scenes there have to be stored first
        if (renderer.surface_state(mem)->surface_writes.loads_new_image(surface))
            store_skipped_surfaces(renderer, mem, surface.address, surface.end());
        const SurfaceDesc drawn = describe_drawn_surface(*render_context);
        store_overwritten_surfaces(renderer, mem, drawn);
        renderer.surface_state(mem)->surface_writes.next_scene(drawn);
    } else {
        renderer.surface_state(mem)->surface_writes.next_scene(std::nullopt);
        render_context->record.color_surface.data = nullptr;
        // The one of the image that is drawn to instead
        render_context->record.color_surface.colorFormat = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
        render_context->record.color_surface.downscale = false;
    }

    // Depth and stencil can't be drawn past the color surface
    const auto [width, height] = get_samples(*render_context);
    render_context->scene_has_draws = false;
    render_context->stored_samples = {};
    render_context->loaded_samples = {};
    // The host image of a multisampled surface doesn't have all of its samples
    bool can_store = rt->multisample_mode == SCE_GXM_MULTISAMPLE_NONE;
    const bool has_memory = can_store && !renderer.disable_surface_sync;
    // For depth and for stencil
    std::array<bool, 2> in_memory{ has_memory && renderer.can_store_samples(true), has_memory && renderer.can_store_samples(false) };
    const bool force_store = depth_stencil_surface && !depth_stencil_surface->disabled() && depth_stencil_surface->force_store;
    SurfaceWrites &writes = renderer.surface_state(mem)->surface_writes;
    const bool loads_image = load_surface && load_surface->force_load
        && !(in_memory[load_surface->depth_data ? 0 : 1] && writes.has_samples_in_memory(load_surface->depth_data.address(), SamplesKind::Depth) && writes.has_samples_in_memory(load_surface->stencil_data.address(), SamplesKind::Stencil));
    if (!load_surface) {
        load_surface = depth_stencil_surface;
    } else if (loads_image) {
        // Only the image of the load surface has its samples, so draw to that one. Its memory stays as it is.
        depth_stencil_surface = load_surface;
        can_store = false;
        in_memory = {};
    }
    if (depth_stencil_surface && !depth_stencil_surface->disabled()) {
        SceGxmDepthStencilSurface &record = render_context->record.depth_stencil_surface;
        record = *depth_stencil_surface;
        record.background_depth = load_surface->background_depth;
        record.stencil = load_surface->stencil;
        record.mask = load_surface->mask;
        record.force_store = force_store;
        const bool stores = force_store && can_store;
        const DepthStencilDesc drawn{ describe_depth(record, width, height), describe_stencil(record, width, height) };
        for (size_t i = 0; i < drawn.size(); i++) {
            const std::optional<SurfaceDesc> &surface = drawn[i];
            if (!surface)
                continue;
            if (stores && renderer.can_store_samples(surface->has_depth())) {
                store_overwritten_surfaces(renderer, mem, *surface);
                render_context->stored_samples[i] = surface;
            } else {
                store_skipped_samples(renderer, mem, surface->address);
            }
        }
        DepthStencilDesc loaded{};
        if (load_surface->force_load)
            loaded = { describe_depth(*load_surface, width, height), describe_stencil(*load_surface, width, height) };
        const SamplesStart start = writes.begin_samples(renderer, mem, loaded, drawn, force_store, in_memory);
        render_context->loaded_samples = loaded;
        if (start == SamplesStart::Memory) {
            for (const std::optional<SurfaceDesc> &surface : loaded) {
                if (surface)
                    finish_writes_to(renderer, mem, surface->address, surface->end());
            }
        }
        record.force_load = start != SamplesStart::Background;
    } else {
        render_context->record.depth_stencil_surface = {};
        render_context->record.depth_stencil_surface.background_depth = 1.0f;
        render_context->record.depth_stencil_surface.mask = 1;
        render_context->record.depth_stencil_surface.unk2 = 1;
    }

    destroy_command_payload(*helper.cmd);

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        gl::set_context(dynamic_cast<gl::GLState &>(renderer), *reinterpret_cast<gl::GLContext *>(render_context), mem, reinterpret_cast<const gl::GLRenderTarget *>(rt), features);
        break;

    case Backend::Vulkan:
        vulkan::set_context(*reinterpret_cast<vulkan::VKContext *>(render_context), mem, reinterpret_cast<vulkan::VKRenderTarget *>(rt), features);
        break;

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
}

void signal_notifications(State &state, MemState &mem, const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification) {
    std::unique_lock<std::mutex> lock(state.notification_mutex);

    for (const SceGxmNotification &notification : { vertex_notification, fragment_notification }) {
        if (!notification.address)
            continue;
        const Address address = notification.address.address();
        const GuestMemoryRange range{ address, sizeof(notification.value) };
        const uint64_t pin = address % alignof(uint32_t) ? 0 : pin_guest_memory(mem, std::span(&range, 1));
        if (!pin) {
            LOG_ERROR("Invalid GPU notification destination {}", log_hex(address));
            continue;
        }
        if (!is_writable_addr_len(mem, address, sizeof(notification.value))
            || !prepare_guest_memory_write(mem, address, sizeof(notification.value))
            || !write_guest_memory(mem, address, &notification.value, sizeof(notification.value)))
            LOG_ERROR("Invalid GPU notification destination {}", log_hex(address));
        unpin_guest_memory(mem, pin);
    }
    state.signal_count++;

    // unlocking before a notify should be faster
    lock.unlock();
    state.notification_ready.notify_all();
}

// Changes the counters of the visibility tests of a scene once the GPU is done with it
static void push_visibility_results(State &state, MemState &mem, Context &context) {
    if (context.visibility_queries.empty())
        return;

    const auto [first, last] = std::ranges::minmax(context.visibility_queries, {}, [](const VisibilityQuery &query) { return query.counter.address(); });
    const Address begin = first.counter.address();
    const Address end = last.counter.address() + sizeof(uint32_t);
    // The counters can share pages with surfaces
    store_skipped_surfaces(state, mem, begin, end);
    // With surface sync, memory has every pixel of a surface, while its image doesn't have the counters
    if (!state.disable_surface_sync)
        state.surface_state(mem)->surface_writes.mark_written(begin, end, 0);

    // All samples of a multisampled scene count, while the host counts the pixels of its images
    const auto [width, height] = context.get_drawn_size();
    const uint32_t samples_per_pixel = context.record.color_surface.downscale ? 1 << context.current_render_target->multisample_mode : 1;
    const float pixels_per_sample = static_cast<float>(state.scale_size(width) * state.scale_size(height)) / (width * height * samples_per_pixel);
    state.completions.push(HostWork{ [&state, &mem, pixels_per_sample, queries = std::exchange(context.visibility_queries, {})]() {
                                        for (const VisibilityQuery &query : queries) {
                                            const uint32_t pixels = query.query ? state.take_query_result(query.query) : 1;
                                            if (pixels == 0)
                                                continue;
                                            // Without a count of its pixels, a visible draw counts as one sample
                                            const bool counted = query.query && state.counts_visible_pixels;
                                            const uint32_t samples = counted ? std::max(static_cast<uint32_t>(std::round(pixels / pixels_per_sample)), 1u) : 1;
                                            const Address address = query.counter.address();
                                            const GuestMemoryRange range{ address, sizeof(uint32_t) };
                                            const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
                                            uint32_t counter = 0;
                                            if (!pin || !is_writable_addr_len(mem, address, sizeof(counter))
                                                || !prepare_guest_memory_write(mem, address, sizeof(counter))
                                                || (query.increment && !read_guest_memory(mem, address, &counter, sizeof(counter)))) {
                                                LOG_ERROR("Invalid visibility counter destination {}", log_hex(address));
                                            } else {
                                                counter = query.increment ? counter + samples : 1;
                                                if (!write_guest_memory(mem, address, &counter, sizeof(counter)))
                                                    LOG_ERROR("Could not write visibility counter at {}", log_hex(address));
                                            }
                                            if (pin)
                                                unpin_guest_memory(mem, pin);
                                        }
                                    },
        begin, end });
}

COMMAND(handle_sync_surface_data) {
    TRACY_FUNC_COMMANDS(handle_sync_surface_data);

    const SceGxmNotification vertex_notification = helper.pop<SceGxmNotification>();
    const SceGxmNotification fragment_notification = helper.pop<SceGxmNotification>();
    // The scene leaves the rest of the memory as it was
    const SurfaceDesc surface = describe_drawn_surface(*render_context);

    const bool store = surface.address && renderer.surface_state(mem)->cpu_read_watch.should_store(renderer, mem, surface);
    // The store writes to the pages it shares with other surfaces
    if (store)
        store_skipped_surfaces(renderer, mem, surface.address, surface.end());
    renderer.end_scene(*render_context, mem, surface, store, renderer.disable_surface_sync);

    // Without draws the scene leaves the depth and stencil as they were
    if (!render_context->scene_has_draws)
        render_context->stored_samples = {};
    renderer.surface_state(mem)->surface_writes.end_samples();
    for (const std::optional<SurfaceDesc> &samples : render_context->stored_samples) {
        if (!samples)
            continue;
        const bool store_samples = renderer.surface_state(mem)->cpu_read_watch.should_store(renderer, mem, *samples);
        if (store_samples) {
            store_skipped_surfaces(renderer, mem, samples->address, samples->end());
            renderer.store_surface(mem, *samples);
        }
        // A skipped store is done before anything uses the memory
        if (store_samples || !renderer.disable_surface_sync)
            renderer.surface_state(mem)->surface_writes.mark_samples_stored(*samples);
    }
    // After the stores of the scene, which would overwrite counters in the same memory
    push_visibility_results(renderer, mem, *render_context);

#if DEBUG_FRAMEBUFFER
    // Before the notification, the game can use the memory for something else after it
    if (store && config.color_surface_debug && surface.bytes_per_pixel() == 4) {
        renderer.completions.push(HostWork{ [&mem, surface]() {
            const std::string filename = fmt::format("color_surface_0x{:X}.png", surface.address);
            const auto guest_pixels = read_surface_memory(mem, surface);
            if (!guest_pixels)
                return;

            const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, 4 };
            const uint32_t row_bytes = surface.width * 4;
            std::vector<uint8_t> pixels(static_cast<size_t>(row_bytes) * surface.height);
            layout::to_linear(image, guest_pixels->data(), pixels.data(), row_bytes, { 0, 0, surface.width, surface.height });

            // Assuming output is RGBA
            const int result = stbi_write_png(filename.c_str(), surface.width, surface.height, 4, pixels.data(), row_bytes);

            if (!result) {
                LOG_TRACE("Fail to save color surface 0x{:X}", surface.address);
            }
        } });
    }
#endif

    // Also without any notification, a thread may wait for the end of the scene itself
    renderer.completions.push(NotificationSignal{ vertex_notification, fragment_notification, &mem });
    renderer.completions.run(renderer, mem, false);
}

COMMAND(handle_mid_scene_flush) {
    TRACY_FUNC_COMMANDS(handle_mid_scene_flush);
    const SceGxmNotification notification = helper.pop<SceGxmNotification>();

    if (renderer.features.enable_memory_mapping && renderer.current_backend == Backend::Vulkan)
        vulkan::mid_scene_flush(*reinterpret_cast<vulkan::VKContext *>(render_context), notification);

    // Without a notification nothing waits for this part of the scene
    if (notification.address) {
        renderer.completions.push(NotificationSignal{ notification, {}, &mem });
        renderer.completions.run(renderer, mem, false);
    }
}

COMMAND(handle_draw) {
    TRACY_FUNC_COMMANDS(handle_draw);
    SceGxmPrimitiveType type = helper.pop<SceGxmPrimitiveType>();
    SceGxmIndexFormat format = helper.pop<SceGxmIndexFormat>();
    Ptr<const void> indices = helper.pop<Ptr<const void>>();
    const std::uint32_t count = helper.pop<const std::uint32_t>();
    const std::uint32_t instance_count = helper.pop<const std::uint32_t>();
    const std::int32_t base_vertex = helper.pop<const std::int32_t>();

    const uint32_t index_bytes = count * (format == SCE_GXM_INDEX_FORMAT_U16 ? 2 : 4);
    finish_writes_to(renderer, mem, indices.address(), indices.address() + index_bytes);
    for (const GXMStreamInfo &stream : render_context->record.vertex_streams) {
        // With memory mapping the size is not known, only the first vertex is looked at
        if (stream.data)
            finish_writes_to(renderer, mem, stream.data.address(), stream.data.address() + std::max<uint32_t>(static_cast<uint32_t>(stream.size), 1));
    }

    if (!render_context->scene_has_draws) {
        render_context->scene_has_draws = true;
        // Without downscale the image has all samples, so it is read as one without multisampling
        const bool downscaled = render_context->record.color_surface.downscale;
        auto &writes = renderer.surface_state(mem)->surface_writes;
        writes.begin_draws(mem, downscaled ? render_context->current_render_target->multisample_mode : SCE_GXM_MULTISAMPLE_NONE);
        // A scene without draws leaves the image as it is, and what the draw reads can still come from it
        if (writes.loads_samples()) {
            const DepthStencilDesc &loaded = render_context->loaded_samples;
            // A transfer after the start of the scene can still be queued
            for (const std::optional<SurfaceDesc> &surface : loaded) {
                if (surface)
                    finish_writes_to(renderer, mem, surface->address, surface->end());
            }
            renderer.load_samples(mem, loaded, render_context->record.depth_stencil_surface);
        }
    }

    // Without a color surface the fragment color is never written to memory. It can only matter if
    // a later draw of the scene reads it back and uses it to discard, to replace the depth or to
    // store to guest memory. Until a render target shows such a draw, skip the color output of its
    // color-less scenes: this lets the host GPU drop the fragment shader of depth only passes altogether.
    // The commands of a scene can be submitted in several parts, so the first reader is only seen
    // when it is drawn: the draws before it in that one scene keep their color skipped.
    GxmRecordState &record = render_context->record;
    RenderTarget *target = render_context->current_render_target;
    const bool has_color_surface = static_cast<bool>(record.color_surface.data);
    if (!has_color_surface && target && !target->color_observed_without_surface) {
        const SceGxmProgram &fragment_program = *record.fragment_program.get(mem)->program.get(mem);
        const bool stores_to_memory = (fragment_program.program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) != 0;
        if (fragment_program.is_frag_color_used() && (fragment_program.is_discard_used() || fragment_program.is_depth_replace_used() || stores_to_memory)) {
            LOG_INFO_ONCE("A scene without color surface reads back the fragment color, keeping its color output");
            target->color_observed_without_surface = true;
        }
    }
    const bool skip_color_output = !has_color_surface && !record.is_maskupdate && !(target && target->color_observed_without_surface);
    if (record.skip_color_output != skip_color_output) {
        record.skip_color_output = skip_color_output;
        if (renderer.current_backend == Backend::Vulkan)
            vulkan::refresh_pipeline(*reinterpret_cast<vulkan::VKContext *>(render_context));
    }

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        gl::draw(dynamic_cast<gl::GLState &>(renderer), *reinterpret_cast<gl::GLContext *>(render_context),
            features, type, format, indices.cast<void>().get(mem), count, instance_count, mem, config, base_vertex);
        break;

    case Backend::Vulkan:
        vulkan::draw(*reinterpret_cast<vulkan::VKContext *>(render_context), type, format, indices.cast<void>(),
            count, instance_count, mem, config, base_vertex);
        break;

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
}
} // namespace renderer

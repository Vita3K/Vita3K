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

#include <renderer/vulkan/surface_cache.h>

#include <gxm/functions.h>
#include <renderer/functions.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <vkutil/vkutil.h>

#include <vulkan/vulkan_format_traits.hpp>

#include <array>
#include <util/align.h>
#include <util/fs.h>
#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cmath>

namespace renderer::vulkan {

// What a copy of the image of a surface holds
static HostPixels get_host_pixels(const ColorSurfaceCacheInfo &surface) {
    const bool is_rgba8 = surface.texture.format == vk::Format::eR8G8B8A8Unorm || surface.texture.format == vk::Format::eR8G8B8A8Srgb;
    if (is_rgba8 && surface.format != SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8)
        return HostPixels::Rgba8;
    if (surface.texture.format == vk::Format::eR16G16B16A16Sfloat && surface.format != SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16)
        return HostPixels::Rgba16f;
    return HostPixels::Guest;
}

static bool has_guest_pixel_size(SceGxmColorBaseFormat format, vk::Format image_format) {
    return vk::blockSize(image_format) * 8 == gxm::bits_per_pixel(format);
}

static vk::ImageView retrieve_surface_gamma_view(vk::Device device, ColorSurfaceCacheInfo &surface) {
    if (!surface.gamma_view) {
        const vk::ImageViewUsageCreateInfo usage_info{
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment
        };
        const vk::ImageViewCreateInfo view_info{
            .pNext = &usage_info,
            .image = surface.texture.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Srgb,
            .components = vkutil::default_comp_mapping,
            .subresourceRange = vkutil::color_subresource_range
        };
        surface.gamma_view = device.createImageView(view_info);
    }
    return surface.gamma_view;
}

void VKSurfaceCache::destroy_framebuffers(vk::ImageView view) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;
    for (auto it = framebuffer_array.begin(); it != framebuffer_array.end();) {
        // if the color of depth-stencil match the one of the render_target, this won't be used anymore
        if (it->first.first == view || it->first.second == view) {
            destroy_queue.add(it->second.standard);
            destroy_queue.add(it->second.shader_interlock);
            it = framebuffer_array.erase(it);
        } else {
            it = std::next(it);
        }
    }
}

void VKSurfaceCache::destroy_casted_textures(ColorSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;
    for (auto &casted : info.casted_textures) {
        destroy_queue.add_buffer(casted.transition_buffer);
        destroy_queue.add(casted.reinterpret_view);
        destroy_queue.add(casted.mip_view);
        destroy_queue.add_image(casted.texture);
    }
    info.casted_textures.clear();
}

void VKSurfaceCache::destroy_surface(ColorSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    state.surface_writes.remove_image(info.data.address());

    // don't forget to destroy in the right order
    destroy_casted_textures(info);

    if (info.gamma_view) {
        destroy_framebuffers(info.gamma_view);
        destroy_queue.add(info.gamma_view);
    }
    if (info.blit_image) {
        destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }
    for (auto &alternate : info.alternate_views) {
        destroy_framebuffers(alternate.view);
        destroy_queue.add(alternate.view);
    }
    info.alternate_views.clear();
    destroy_queue.add(info.reinterpret_store_view);
    destroy_queue.add(info.mip_view);
    // the flag describes the cast views of this surface, not the next one reusing its cache entry
    info.has_phase_view = false;

    destroy_framebuffers(info.texture.view);
    destroy_queue.add_image(info.texture);
}

void VKSurfaceCache::destroy_surface(DepthStencilSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    for (auto &read_only : info.read_surfaces) {
        destroy_queue.add_image(read_only.stencil_view);
        destroy_queue.add_image(read_only.depth_view);
    }
    info.read_surfaces.clear();

    if (info.blit_image) {
        destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }

    destroy_queue.add(info.depth_view);
    destroy_queue.add(info.stencil_view);

    destroy_framebuffers(info.texture.view);
    destroy_queue.add_image(info.texture);
}

VKSurfaceCache::VKSurfaceCache(VKState &state)
    : state(state) {
    color_surface_queue.init(max_surfaces_allowed);
    ds_surface_queue.init(max_surfaces_allowed);
}

void VKSurfaceCache::cleanup() {
    for (auto &[key, fb] : framebuffer_array) {
        state.device.destroy(fb.standard);
        state.device.destroy(fb.shader_interlock);
    }
    framebuffer_array.clear();

    for (auto &item : color_surface_queue.items) {
        auto &info = item.content;
        for (auto &casted : info.casted_textures) {
            casted.transition_buffer.destroy();
            if (casted.reinterpret_view) {
                state.device.destroy(casted.reinterpret_view);
                casted.reinterpret_view = nullptr;
            }
            if (casted.mip_view)
                state.device.destroy(casted.mip_view);
            casted.texture.destroy();
        }
        info.casted_textures.clear();

        for (const auto &alternate : info.alternate_views)
            state.device.destroy(alternate.view);
        info.alternate_views.clear();
        if (info.reinterpret_store_view) {
            state.device.destroy(info.reinterpret_store_view);
            info.reinterpret_store_view = nullptr;
        }
        info.has_phase_view = false;
        if (info.mip_view) {
            state.device.destroy(info.mip_view);
            info.mip_view = nullptr;
        }
        if (info.gamma_view) {
            state.device.destroy(info.gamma_view);
            info.gamma_view = nullptr;
        }

        if (info.blit_image)
            info.blit_image->destroy();

        info.texture.destroy();
    }

    for (auto &item : ds_surface_queue.items) {
        auto &info = item.content;
        for (auto &read_surface : info.read_surfaces) {
            read_surface.depth_view.destroy();
            read_surface.stencil_view.destroy();
        }
        info.read_surfaces.clear();

        if (info.depth_view) {
            state.device.destroy(info.depth_view);
            info.depth_view = nullptr;
        }
        if (info.stencil_view) {
            state.device.destroy(info.stencil_view);
            info.stencil_view = nullptr;
        }

        if (info.blit_image)
            info.blit_image->destroy();

        info.texture.destroy();
    }

    for (ReinterpretDescriptorSlot &slot : reinterpret_desc_slots) {
        for (vk::DescriptorPool pool : slot.pools)
            state.device.destroyDescriptorPool(pool);
        slot.pools.clear();
        slot.sets.clear();
        slot.next = 0;
        slot.frame_timestamp = 0;
    }

    if (reinterpret_pipeline) {
        state.device.destroy(reinterpret_pipeline);
        state.device.destroy(reinterpret_pipeline_layout);
        state.device.destroy(reinterpret_desc_layout);
        state.device.destroy(reinterpret_shader);
        if (reinterpret_sampler) {
            state.device.destroy(reinterpret_sampler);
            reinterpret_sampler = nullptr;
        }
        reinterpret_pipeline = nullptr;
    }

    color_address_lookup.clear();
    depth_address_lookup.clear();
    stencil_address_lookup.clear();
    target = nullptr;
    last_written_surface = nullptr;
}

uint32_t VKSurfaceCache::get_surface_mip_levels(vk::Format format, uint32_t width, uint32_t height) {
    if (state.res_multiplier <= 1.0f)
        return 1;

    auto it = mipmappable_formats.find(format);
    if (it == mipmappable_formats.end()) {
        constexpr vk::FormatFeatureFlags needed = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        const vk::FormatFeatureFlags features = state.physical_device.getFormatProperties(format).optimalTilingFeatures;
        it = mipmappable_formats.emplace(format, (features & needed) == needed).first;
    }

    if (!it->second)
        return 1;

    const uint32_t wanted = static_cast<uint32_t>(std::ceil(std::log2(state.res_multiplier))) + 1;
    return std::min<uint32_t>(wanted, std::bit_width(std::max(width, height)));
}

void VKSurfaceCache::generate_mipmaps(vkutil::Image &image, uint32_t mip_levels) {
    vk::CommandBuffer cmd_buffer = reinterpret_cast<VKContext *>(state.context)->prerender_cmd;

    const auto level_barrier = [&](uint32_t level, uint32_t count, vk::AccessFlags src_access, vk::AccessFlags dst_access) {
        return vk::ImageMemoryBarrier{
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image.image,
            .subresourceRange = { vk::ImageAspectFlagBits::eColor, level, count, 0, 1 }
        };
    };

    const vk::ImageMemoryBarrier start_barriers[] = {
        level_barrier(0, 1, vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferRead),
        level_barrier(1, mip_levels - 1, vk::AccessFlags(), vk::AccessFlagBits::eTransferWrite)
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
        vk::DependencyFlags(), {}, {}, start_barriers);

    int32_t width = static_cast<int32_t>(image.width);
    int32_t height = static_cast<int32_t>(image.height);
    for (uint32_t level = 1; level < mip_levels; level++) {
        const int32_t level_width = std::max(width / 2, 1);
        const int32_t level_height = std::max(height / 2, 1);
        const vk::ImageBlit blit{
            .srcSubresource = { vk::ImageAspectFlagBits::eColor, level - 1, 0, 1 },
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ width, height, 1 } },
            .dstSubresource = { vk::ImageAspectFlagBits::eColor, level, 0, 1 },
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ level_width, level_height, 1 } }
        };
        cmd_buffer.blitImage(image.image, vk::ImageLayout::eGeneral, image.image, vk::ImageLayout::eGeneral, blit, vk::Filter::eLinear);

        const vk::ImageMemoryBarrier barrier = level_barrier(level, 1, vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferRead);
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), {}, {}, barrier);

        width = level_width;
        height = level_height;
    }

    const vk::ImageMemoryBarrier end_barrier = level_barrier(0, mip_levels, vk::AccessFlagBits::eTransferWrite,
        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eColorAttachmentOutput,
        vk::DependencyFlags(), {}, {}, end_barrier);
}

vk::ImageView VKSurfaceCache::retrieve_alternate_view(ColorSurfaceCacheInfo &info, vk::Format format, vk::ComponentMapping mapping, uint32_t levels, bool sampled_only) {
    for (const auto &alternate : info.alternate_views) {
        if (alternate.format == format && alternate.mapping == mapping && alternate.levels == levels && alternate.sampled_only == sampled_only)
            return alternate.view;
    }

    const vk::ImageViewUsageCreateInfo sampled_usage{
        .usage = vk::ImageUsageFlagBits::eSampled
    };
    const vk::ImageViewCreateInfo view_info{
        .pNext = sampled_only ? &sampled_usage : nullptr,
        .image = info.texture.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .components = mapping,
        .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, levels, 0, 1 }
    };
    const vk::ImageView view = state.device.createImageView(view_info);
    info.alternate_views.push_back({ view, format, mapping, levels, sampled_only });
    return view;
}

void VKSurfaceCache::init_color_surface_image(vkutil::Image &image, bool storage, uint32_t mip_levels) {
    // we might have to create a non-srgb/linear view later if this surface is used for presentation
    const bool need_mutable_rgba8 = (image.format == vk::Format::eR8G8B8A8Unorm || image.format == vk::Format::eR8G8B8A8Srgb);
    // 64-bit surfaces may be read back through an R32G32_UINT view by the typeless
    // reinterpret compute pass (any 64-bit format is in the same compatibility class),
    // which also needs a mutable format.
    const bool need_mutable_64bit = (vk::blockSize(image.format) == 8);
    const bool need_mutable = need_mutable_rgba8 || need_mutable_64bit;
    const vk::ImageCreateFlags image_create_flags = need_mutable ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags();
    const void *image_info_pNext = nullptr;
    if (support_image_format_specifier && need_mutable_rgba8) {
        static const vk::Format view_formats[] = { vk::Format::eR8G8B8A8Unorm, vk::Format::eR8G8B8A8Srgb };
        static const vk::ImageFormatListCreateInfoKHR image_info_formats{
            .viewFormatCount = 2,
            .pViewFormats = view_formats
        };
        image_info_pNext = &image_info_formats;
    }

    vk::ImageUsageFlags surface_usages = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eInputAttachment;
    if (storage)
        surface_usages |= vk::ImageUsageFlagBits::eStorage;
    image.init_image(surface_usages, vkutil::default_comp_mapping, image_create_flags, image_info_pNext, mip_levels);
}

void VKSurfaceCache::flush_scene_writes() {
    if (written_x1 > written_x0 && written_y1 > written_y0 && rendered_surface) {
        for (auto &casted : rendered_surface->casted_textures) {
            if (!casted.valid)
                continue;
            if (casted.dirty_x1 <= casted.dirty_x0 || casted.dirty_y1 <= casted.dirty_y0) {
                casted.dirty_x0 = written_x0;
                casted.dirty_y0 = written_y0;
                casted.dirty_x1 = written_x1;
                casted.dirty_y1 = written_y1;
            } else {
                casted.dirty_x0 = std::min(casted.dirty_x0, written_x0);
                casted.dirty_y0 = std::min(casted.dirty_y0, written_y0);
                casted.dirty_x1 = std::max(casted.dirty_x1, written_x1);
                casted.dirty_y1 = std::max(casted.dirty_y1, written_y1);
            }
        }
    }
    written_x0 = written_y0 = INT32_MAX;
    written_x1 = written_y1 = 0;
}

bool VKSurfaceCache::add_storage_to_rendered_surface() {
    if (!rendered_surface || rendered_surface->texture.has_storage)
        return false;

    ColorSurfaceCacheInfo &info = *rendered_surface;
    vkutil::Image &old_image = info.texture;
    VKContext &context = *static_cast<VKContext *>(state.context);
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    // remember it for the next time this surface is created
    storage_surfaces.insert(info.data.address());

    vkutil::Image image(old_image.width, old_image.height, old_image.format);
    init_color_surface_image(image, true, info.mip_levels);

    const vk::ImageCopy image_copy{
        .srcSubresource = vkutil::color_subresource_layer,
        .dstSubresource = vkutil::color_subresource_layer,
        .extent = { old_image.width, old_image.height, 1 }
    };
    // the draws before the copy wrote the surface as a color attachment, which the render pass does not make visible
    const vk::MemoryBarrier source_barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead
    };
    const auto copy_to_replacement = [&](vk::CommandBuffer cmd_buffer) {
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), source_barrier, {}, {});
        image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        cmd_buffer.copyImage(old_image.image, vkutil::get_underlying_layout(old_image.layout), image.image, vk::ImageLayout::eTransferDstOptimal, image_copy);
        image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    };

    // The prerender buffer is submitted before the render buffer, and the copies of this surface it holds (for
    // the textures cast from it) now read the replacement: fill it with the surface as the scene found it
    copy_to_replacement(context.prerender_cmd);
    if (info.mip_levels > 1) {
        vkutil::transition_image_layout_discard(context.prerender_cmd, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info.mip_levels - 1, 0, 1 });
        // the mip levels are made again from the next sample
        info.mipmap_scene = 0;
    }
    // then with what the draws of the scene so far made of it
    copy_to_replacement(context.render_cmd);

    // the views and framebuffers of the old image can still be used by the scenes in flight
    destroy_framebuffers(old_image.view);
    if (info.gamma_view) {
        destroy_framebuffers(info.gamma_view);
        destroy_queue.add(info.gamma_view);
        info.gamma_view = nullptr;
    }
    for (auto &alternate : info.alternate_views) {
        destroy_framebuffers(alternate.view);
        destroy_queue.add(alternate.view);
    }
    info.alternate_views.clear();
    destroy_queue.add(info.mip_view);
    info.mip_view = nullptr;
    // the reinterpret store view was created on the old image, recreate it on the replacement
    destroy_queue.add(info.reinterpret_store_view);
    destroy_queue.add_image(old_image);
    old_image = std::move(image);
    return true;
}

SurfaceRetrieveResult VKSurfaceCache::retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color) {
    // Create the key to access the cache struct
    const uint32_t address = color->data.address();

    const uint32_t original_width = color->width;
    const uint32_t original_height = color->height;

    uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    bool overlap = true;

    // Of course, this works under the assumption that range must be unique :D
    auto ite = color_address_lookup.upper_bound(address);
    if (ite == color_address_lookup.begin())
        // no match
        overlap = false;
    else
        --ite;
    // ite is now the first item with an address lower or equal to key

    overlap = (overlap && (ite->first + ite->second->total_bytes) > address);

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(color->colorFormat);
    vk::Format vk_format = color::translate_surface_format(base_format,
        state.support_native_rgba4_surface, state.features.support_shader_interlock);

    SurfaceTiling tiling;
    if (color->surfaceType == SCE_GXM_COLOR_SURFACE_LINEAR)
        tiling = SurfaceTiling::Linear;
    else if (color->surfaceType == SCE_GXM_COLOR_SURFACE_SWIZZLED)
        tiling = SurfaceTiling::Swizzled;
    else
        tiling = SurfaceTiling::Tiled;

    const bool is_srgb = color->gamma != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    uint32_t bytes_per_stride = color->strideInPixels * gxm::bits_per_pixel(base_format) / 8;
    // The tiles of the last row are whole in memory
    const SurfaceDesc surface = describe_color_surface(*color);
    uint32_t total_surface_size = surface.end() - address;

    VKContext *context = reinterpret_cast<VKContext *>(state.context);

    if (overlap) {
        ColorSurfaceCacheInfo &info = *ite->second;

        // There are four situations I think of:
        // 1. Different base address, lookup for write, in this case, if the cached surface range contains the given address, then
        // probably this cached surface has already been freed GPU-wise. So erase.
        // 2. Same base address, but width and height change to be larger, or format change if write. Remake a new one for both read and write situation.
        // 3. Out of cache range. In write case, create a new one, in read case, lul
        // 4. Read situation with smaller width and height, probably need to extract the needed region out.
        // 5. the surface is a gbuffer and we are currently trying to read the 2nd component, in this case key == ite->first + 4
        const bool addr_in_range_of_cache = ((address + total_surface_size) <= (ite->first + info.total_bytes + 4));
        const bool cache_probably_freed = (ite->first != address) && addr_in_range_of_cache;
        // below 1x two guest sizes can have the same host size
        const bool surface_extent_changed = info.original_height < original_height || bytes_per_stride != info.stride_bytes || tiling != info.tiling;
        bool surface_stat_changed = false;

        if (ite->first == address)
            surface_stat_changed = surface_extent_changed || info.original_width < original_width || base_format != info.format;

        const bool invalidated = cache_probably_freed || surface_stat_changed || !addr_in_range_of_cache;
        if (invalidated) {
            destroy_surface(info);
            color_address_lookup.erase(ite);
            color_surface_queue.set_as_lru(&info);
        } else {
            color_surface_queue.set_as_mru(&info);

            info.guest_format = color->colorFormat;
            // A smaller scene leaves the rest of the image as it is
            const SurfaceDesc whole = surface.widened(mem, info.original_width, info.original_height);
            if (state.surface_writes.begin_scene(state, mem, whole, false) && load_color_surface(mem, info, whole))
                state.surface_writes.mark_loaded(whole.address);

            last_written_surface = &info;
            rendered_surface = &info;
            info.written_scene = context->scene_timestamp;

            // if this surface has not been rendered to for the last 60 frames, consider it is not safe not to render all shaders to it
            constexpr uint64_t big_delay_between_frames = 60;
            state.pipeline_cache.can_use_deferred_compilation = state.frame_timestamp - info.last_frame_rendered < big_delay_between_frames;
            info.last_frame_rendered = state.frame_timestamp;

            if (state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb) {
                return { retrieve_surface_gamma_view(state.device, info), &info.texture };
            } else if (vk_format == info.texture.format) {
                return { info.texture.view, &info.texture };
            } else {
                // using both srgb/linear
                return { retrieve_alternate_view(info, vk_format, vkutil::default_comp_mapping, 1, false), &info.texture };
            }
        }
    }

    // get the least recently used (probably unused) color surface
    ColorSurfaceCacheInfo &info_added = *color_surface_queue.get_lru();
    if (info_added.texture.image) {
        // the image may be the only copy of its last scene
        const Address evicted = info_added.data.address();
        store_skipped_surfaces(state, mem, evicted, evicted + 1);
        // deferred destruction of the existing surface
        destroy_surface(info_added);
    }
    if (info_added.data)
        color_address_lookup.erase(info_added.data.address());

    color_surface_queue.set_as_mru(&info_added);
    info_added.last_frame_rendered = state.frame_timestamp;

    color_address_lookup[address] = &info_added;

    info_added.width = width;
    info_added.height = height;
    info_added.original_width = original_width;
    info_added.original_height = original_height;
    info_added.stride_bytes = bytes_per_stride;
    info_added.data = color->data;
    info_added.total_bytes = total_surface_size;
    info_added.format = base_format;
    info_added.guest_format = color->colorFormat;
    info_added.tiling = tiling;
    // only remember the swizzle here, it will be useful if we get to present or sample from this image with a different swizzle
    info_added.swizzle = color::translate_swizzle(color->colorFormat);

    vkutil::Image &image = info_added.texture;
    image.width = width;
    image.height = height;
    image.format = state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb
        ? vk::Format::eR8G8B8A8Unorm
        : vk_format;
    image.layout = vkutil::ImageLayout::Undefined;

    info_added.mip_levels = get_surface_mip_levels(vk_format, image.width, image.height);
    info_added.written_scene = context->scene_timestamp;
    info_added.mipmap_scene = 0;
    init_color_surface_image(image, state.features.support_shader_interlock && storage_surfaces.contains(address), info_added.mip_levels);

    // do it in the prerender if we read from this texture in the same scene (although this would be useless)
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;
    // must do a first transition to draw the placeholder color
    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);

    vk::ClearColorValue clear_color{ std::array<float, 4>({ 0.0f, 0.0f, 0.0f, 0.0f }) };
    cmd_buffer.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_color, vkutil::color_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    if (info_added.mip_levels > 1)
        vkutil::transition_image_layout_discard(cmd_buffer, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info_added.mip_levels - 1, 0, 1 });

    last_written_surface = &info_added;
    rendered_surface = &info_added;
    if (state.surface_writes.begin_scene(state, mem, surface, true) && load_color_surface(mem, info_added, surface))
        state.surface_writes.mark_loaded(surface.address);

    // it's not impossible that this surface will be rendered once and only used after, so do not skip any shader on it
    state.pipeline_cache.can_use_deferred_compilation = false;

    if (state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb)
        return { retrieve_surface_gamma_view(state.device, info_added), &info_added.texture };
    return { info_added.texture.view, &info_added.texture };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_color_surface_as_texture(Address surface, const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only) {
    // Create the key to access the cache struct
    const uint32_t address = (texture.data_addr << 2);

    const uint32_t original_width = gxm::get_width(texture);
    const uint32_t original_height = gxm::get_height(texture);

    const uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    const uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    const auto ite = color_address_lookup.find(surface);
    if (ite == color_address_lookup.end())
        return std::nullopt;

    const vk::ComponentMapping swizzle = texture::translate_swizzle(gxm::get_format(texture));
    vk::Format vk_format = color::translate_surface_format(base_format,
        state.support_native_rgba4_surface, state.features.support_shader_interlock);

    const bool is_srgb = texture.gamma_mode != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    uint32_t stride_bytes = 0;
    SurfaceTiling tiling = SurfaceTiling::Swizzled;
    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        stride_bytes = gxm::get_stride_in_bytes(texture);
        tiling = SurfaceTiling::Linear;
    } else {
        uint32_t pixel_stride = original_width;
        switch (texture.texture_type()) {
        case SCE_GXM_TEXTURE_LINEAR:
            // when the texture is linear, the stride should be aligned to 8 pixels
            tiling = SurfaceTiling::Linear;
            pixel_stride = align(pixel_stride, 8);
            break;
        case SCE_GXM_TEXTURE_TILED:
            // tiles are 32x32
            tiling = SurfaceTiling::Tiled;
            pixel_stride = align(pixel_stride, 32);
            break;
        case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
            pixel_stride = next_power_of_two(pixel_stride);
            break;
        default:
            break;
        }
        stride_bytes = pixel_stride * gxm::bits_per_pixel(base_format) / 8;
    }
    uint32_t total_surface_size = stride_bytes * original_height;
    // A part of a surface ends before the end of its last row
    if (tiling == SurfaceTiling::Linear)
        total_surface_size -= stride_bytes - std::min<uint32_t>(stride_bytes, original_width * gxm::bits_per_pixel(base_format) / 8);

    ColorSurfaceCacheInfo &info = *ite->second;

    if (base_format != info.format) {
        // the pixels of the images can't be copied to each other
        if (!has_guest_pixel_size(base_format, vk_format) || !has_guest_pixel_size(info.format, info.texture.format))
            return std::nullopt;
        // A copy would keep the component order of the image. With surface sync guest memory has the right one.
        if (!state.disable_surface_sync
            && (base_format == SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4 || !holds_guest_bits(info.guest_format, get_host_pixels(info))))
            return std::nullopt;
    }

    if (tiling != info.tiling || info.stride_bytes != stride_bytes)
        // if the tiling is different, also don't try to match them
        // about the strides, I've yet to see a case where the byte stride is different
        return std::nullopt;

    // Check if we can use this surface
    bool addr_in_range_of_cache = ((address + total_surface_size) <= (ite->first + info.total_bytes + 4));

    if (ite->first != address && !addr_in_range_of_cache)
        // persona 4 sample from the top of a texture while the bottom wasn't rendered to, the fact that both the surface and
        // the texture start at the same location should be enough
        return std::nullopt;

    uint32_t bytes_per_pixel_requested = gxm::bits_per_pixel(base_format) / 8;
    uint32_t bytes_per_pixel_in_store = gxm::bits_per_pixel(info.format) / 8;

    if (std::max(bytes_per_pixel_requested, bytes_per_pixel_in_store) % std::min(bytes_per_pixel_requested, bytes_per_pixel_in_store) != 0)
        return std::nullopt;

    // TODO: this is true only for linear textures (and also kind of for tiled textures) (and in this case start_x = 0),
    // for swizzled textures this is different
    const uint32_t data_delta = address - ite->first;
    uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / stride_bytes) * state.res_multiplier);
    uint32_t start_x = static_cast<uint32_t>((data_delta % stride_bytes) / bytes_per_pixel_requested * state.res_multiplier);

    // In pixels of the texture
    const uint32_t image_width = info.width * bytes_per_pixel_in_store / bytes_per_pixel_requested;
    if (start_x >= image_width || start_sourced_line >= info.height)
        return std::nullopt;

    if (static_cast<uint16_t>(start_sourced_line + height) > info.height)
        LOG_WARN_ONCE("Trying to use texture partially in the surface cache");

    const bool is_typeless_cast = bytes_per_pixel_requested != bytes_per_pixel_in_store;

    // The compute reinterpret pass is made for a 64-bit surface read as a 32-bit view at its start
    // (Uncharted's G-buffer normals), at an upscaled resolution. Other patterns keep the buffer path.
    const uint32_t native_byte_offset = data_delta % stride_bytes;
    const uint32_t sub_texel_byte = bytes_per_pixel_in_store ? (native_byte_offset % bytes_per_pixel_in_store) : 0u;
    const uint32_t guard_ratio = bytes_per_pixel_requested ? (bytes_per_pixel_in_store / bytes_per_pixel_requested) : 0u;
    const uint32_t guard_store_col = native_byte_offset / bytes_per_pixel_in_store;

    // A cast view can start on either 32-bit word of a 64-bit store texel. Games that read both
    // words bind two byte-offset views, while others bind one view and select the word with a
    // shader-side UV offset. Which layout the cast needs is only known once a phase view is seen.
    const bool cast_phase_hi = is_typeless_cast && bytes_per_pixel_in_store != 0 && bytes_per_pixel_requested != 0
        && (sub_texel_byte / bytes_per_pixel_requested) != 0;
    if (cast_phase_hi)
        info.has_phase_view = true;

    // The compute pass writes through a storage view, so the destination format must support
    // storage images; devices without it keep the existing transfer path.
    const bool destination_supports_storage = static_cast<bool>(
        state.physical_device.getFormatProperties(vk_format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage);
    const bool use_compute_deinterleave = state.res_multiplier > 1.0f
        && bytes_per_pixel_in_store == 8 && bytes_per_pixel_requested == 4 && guard_ratio == 2
        && guard_store_col == 0 && start_sourced_line == 0
        && (sub_texel_byte % bytes_per_pixel_requested) == 0
        && info.original_width > 0 && info.original_height > 0
        && destination_supports_storage;
    // A wide view (twice the store width) expects both 32-bit words of each 64-bit store
    // texel interleaved, while separate byte-offset views each expect only their own word.
    const bool cast_interleaves = use_compute_deinterleave && !info.has_phase_view
        && width == guard_ratio * info.texture.width;

    // We should be able to use this texture, so set it as mru
    color_surface_queue.set_as_mru(&info);

    const vk::ImageView color_handle_view = reinterpret_cast<VKContext *>(state.context)->current_color_view;
    const bool is_same_image = (color_handle_view == info.texture.view)
        || std::ranges::any_of(info.alternate_views, [&](const auto &alternate) { return alternate.view == color_handle_view; })
        || (info.gamma_view && color_handle_view == info.gamma_view);
    // the interlock storage image is UNORM, its sRGB views can only be sampled
    const bool sampled_only = state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb;

    const auto sample_whole_surface = [&](bool use_alternate, vk::ComponentMapping mapping) -> TextureLookupResult {
        // blits average in the storage format, which only matches the read when it uses the same format
        if ((info.mip_levels == 1) || base_level_only || (use_alternate && (vk_format != info.texture.format))) {
            if (!use_alternate)
                return { info.texture.view, info.texture.layout, info.texture.format };

            return { retrieve_alternate_view(info, vk_format, mapping, 1, sampled_only), info.texture.layout, vk_format };
        }

        const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;
        if ((info.mipmap_scene <= info.written_scene || &info == last_written_surface) && info.mipmap_scene != scene_timestamp) {
            generate_mipmaps(info.texture, info.mip_levels);
            info.mipmap_scene = scene_timestamp;
        }

        if (use_alternate)
            return { retrieve_alternate_view(info, vk_format, mapping, info.mip_levels, sampled_only), info.texture.layout, vk_format, true };

        if (!info.mip_view) {
            vk::ImageViewCreateInfo view_info{
                .image = info.texture.image,
                .viewType = vk::ImageViewType::e2D,
                .format = info.texture.format,
                .components = vkutil::default_comp_mapping,
                .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, info.mip_levels, 0, 1 }
            };
            info.mip_view = state.device.createImageView(view_info);
        }
        return { info.mip_view, info.texture.layout, info.texture.format, true };
    };

    if (state.features.use_texture_viewport && base_format == info.format) {
        // use a texture viewport
        *texture_viewport = {
            .ratio = {
                original_width / static_cast<float>(info.original_width),
                original_height / static_cast<float>(info.original_height) },
            .offset = { start_x / static_cast<float>(info.width), start_sourced_line / static_cast<float>(info.height) }
        };

        // use the other view with the correct swizzle / gamma correction if anything differs
        const bool use_alternate = vk_format != info.texture.format || swizzle != info.swizzle;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(info.swizzle, swizzle));
        result.format = info.texture.format;
        return result;
    }

    if (is_same_image || (start_sourced_line != 0) || (start_x != 0) || (info.width != width) || (info.height != height) || (info.format != base_format)) {
        const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

        std::vector<CastedTexture> &casted_vec = info.casted_textures;

        CastedTexture *casted = nullptr;

        // Look in cast cache and grab one. The cache really does not store immediate grab on now, but rather to reduce the synchronization in the pipeline (use different texture)
        for (size_t i = 0; i < casted_vec.size();) {
            if ((casted_vec[i].cropped_height == height) && (casted_vec[i].cropped_width == width) && (casted_vec[i].cropped_y == start_sourced_line) && (casted_vec[i].cropped_x == start_x) && (casted_vec[i].format == base_format) && (casted_vec[i].texture.format == vk_format) && (casted_vec[i].compute_reinterpret == use_compute_deinterleave) && (casted_vec[i].interleave_layout == cast_interleaves)) {
                casted = &casted_vec[i];

                if (casted->scene_timestamp == scene_timestamp) {
                    // already copied for this scene, don't do it again
                    return TextureLookupResult{
                        (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
                        casted->texture.layout,
                        casted->texture.format,
                        (casted->mip_view != nullptr) && !base_level_only,
                        is_typeless_cast && casted->interleave_layout,
                        cast_phase_hi,
                        is_typeless_cast && !casted->interleave_layout && info.has_phase_view
                    };
                }

                break;
            } else {
                i++;
            }
        }

        // use prerender cmd as we can't copy an image or use pipeline barriers in a render pass
        VKContext *context = reinterpret_cast<VKContext *>(state.context);
        vk::CommandBuffer cmd_buffer = context->prerender_cmd;

        // the texture keeps its content between scenes, so only what was drawn since needs a copy
        const bool image_to_image = bytes_per_pixel_requested == bytes_per_pixel_in_store;
        // Without surface sync, the texture can go past the image
        const int32_t copy_width = static_cast<int32_t>(std::min<uint32_t>(width, image_width - start_x));
        const int32_t copy_height = static_cast<int32_t>(std::min<uint32_t>(height, info.height - start_sourced_line));
        int32_t part_x0 = 0, part_y0 = 0, part_x1 = copy_width, part_y1 = copy_height;
        bool partial_copy = false;
        if (casted && casted->valid && image_to_image) {
            part_x0 = std::max<int32_t>(casted->dirty_x0 - static_cast<int32_t>(start_x), 0);
            part_y0 = std::max<int32_t>(casted->dirty_y0 - static_cast<int32_t>(start_sourced_line), 0);
            part_x1 = std::min<int32_t>(casted->dirty_x1 - static_cast<int32_t>(start_x), copy_width);
            part_y1 = std::min<int32_t>(casted->dirty_y1 - static_cast<int32_t>(start_sourced_line), copy_height);
            casted->dirty_x0 = casted->dirty_y0 = casted->dirty_x1 = casted->dirty_y1 = 0;
            casted->scene_timestamp = scene_timestamp;
            if (part_x1 <= part_x0 || part_y1 <= part_y0)
                return TextureLookupResult{
                    (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
                    casted->texture.layout,
                    casted->texture.format,
                    (casted->mip_view != nullptr) && !base_level_only,
                    is_typeless_cast && casted->interleave_layout,
                    cast_phase_hi,
                    is_typeless_cast && !casted->interleave_layout && info.has_phase_view
                };
            partial_copy = true;
        }

        // The surface was written by an earlier render pass (as a color attachment, or as a storage image
        // with shader interlock) and the render pass only declares an outgoing dependency for depth/stencil.
        // Make these writes available to the copies below. Including the transfer stage also makes sure an
        // earlier scene is done reading the transition buffer before it gets overwritten.
        const vk::ImageLayout surface_layout = vkutil::get_underlying_layout(info.texture.layout);
        const vk::ImageMemoryBarrier surface_barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = surface_layout,
            .newLayout = surface_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = info.texture.image,
            .subresourceRange = vkutil::color_subresource_range
        };
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, surface_barrier);

        if (casted == nullptr) {
            // Try to crop + cast
            casted_vec.resize(casted_vec.size() + 1);
            casted = &casted_vec[casted_vec.size() - 1];
            *casted = CastedTexture{
                .cropped_x = start_x,
                .cropped_y = start_sourced_line,
                .cropped_width = width,
                .cropped_height = height,
                .format = base_format,
                .interleave_layout = cast_interleaves,
                .compute_reinterpret = use_compute_deinterleave
            };
            casted->texture.width = width;
            casted->texture.height = height;
            casted->texture.format = vk_format;

            // find the swizzle we need to apply
            const std::uint8_t components_in_store = vk::componentCount(info.texture.format);
            const std::uint8_t components_requested = vk::componentCount(vk_format);
            vk::ComponentMapping resulting_swizzle;
            // Only take into consideration the current swizzle when it makes sense
            // (Not perfect but better than doing this all the time)
            if (bytes_per_pixel_requested == bytes_per_pixel_in_store && components_in_store == components_requested)
                resulting_swizzle = vkutil::color_to_texture_swizzle(info.swizzle, swizzle);
            else
                resulting_swizzle = swizzle;

            // mip generation averages neighbouring texels, which would mix the low and high
            // 32-bit words of an interleaved cast, so it only uses its base level
            casted->mip_levels = cast_interleaves ? 1 : get_surface_mip_levels(vk_format, casted->texture.width, casted->texture.height);
            if (use_compute_deinterleave) {
                // the compute pass writes this image through an R32_UINT storage view, the consumer samples its real format view
                casted->texture.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eStorage,
                    resulting_swizzle, vk::ImageCreateFlagBits::eMutableFormat, nullptr, casted->mip_levels);
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::StorageImage);
            } else {
                casted->texture.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc, resulting_swizzle, vk::ImageCreateFlags(), nullptr, casted->mip_levels);
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
            }
            if (casted->mip_levels > 1) {
                const vk::ImageSubresourceRange mip_range{ vk::ImageAspectFlagBits::eColor, 1, casted->mip_levels - 1, 0, 1 };
                vkutil::transition_image_layout_discard(cmd_buffer, casted->texture.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite, mip_range);

                vk::ImageViewCreateInfo view_info{
                    .image = casted->texture.image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk_format,
                    .components = resulting_swizzle,
                    .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, casted->mip_levels, 0, 1 }
                };
                casted->mip_view = state.device.createImageView(view_info);
            }
        } else if (partial_copy) {
            casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        } else {
            casted->texture.transition_to_discard(cmd_buffer, use_compute_deinterleave ? vkutil::ImageLayout::StorageImage : vkutil::ImageLayout::TransferDst);
        }

        casted->scene_timestamp = scene_timestamp;
        casted->valid = image_to_image;
        casted->dirty_x0 = casted->dirty_y0 = casted->dirty_x1 = casted->dirty_y1 = 0;

        // the surface may have been written by a previous render pass that is still running
        const vk::MemoryBarrier source_barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead
        };
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader,
            vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), source_barrier, {}, {});

        if (image_to_image) {
            vk::ImageCopy image_copy{
                .srcSubresource = vkutil::color_subresource_layer,
                .srcOffset = { static_cast<int32_t>(start_x) + part_x0, static_cast<int32_t>(start_sourced_line) + part_y0, 0 },
                .dstSubresource = vkutil::color_subresource_layer,
                .dstOffset = { part_x0, part_y0, 0 },
                .extent = {
                    // Don't try to copy what is in the stride
                    static_cast<uint32_t>(part_x1 - part_x0),
                    static_cast<uint32_t>(part_y1 - part_y0),
                    1 }
            };
            cmd_buffer.copyImage(info.texture.image, vk::ImageLayout::eGeneral, casted->texture.image, vk::ImageLayout::eTransferDstOptimal, image_copy);
        } else if (use_compute_deinterleave) {
            LOG_INFO_ONCE("Game is doing typeless copies");
            ensure_reinterpret_pipeline();
            const uint32_t half_index = sub_texel_byte / bytes_per_pixel_requested;

            if (!casted->reinterpret_view) {
                vk::ImageViewCreateInfo reinterpret_view_info{
                    .image = casted->texture.image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk::Format::eR32Uint,
                    .components = {},
                    .subresourceRange = vkutil::color_subresource_range
                };
                casted->reinterpret_view = state.device.createImageView(reinterpret_view_info);
            }

            if (!info.reinterpret_store_view) {
                vk::ImageViewCreateInfo store_view_info{
                    .image = info.texture.image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk::Format::eR32G32Uint,
                    .components = {},
                    .subresourceRange = vkutil::color_subresource_range
                };
                info.reinterpret_store_view = state.device.createImageView(store_view_info);
            }

            const vk::ImageLayout store_layout = vkutil::get_underlying_layout(info.texture.layout);
            vk::ImageMemoryBarrier store_to_compute{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
                .dstAccessMask = vk::AccessFlagBits::eShaderRead,
                .oldLayout = store_layout,
                .newLayout = store_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = info.texture.image,
                .subresourceRange = vkutil::color_subresource_range
            };
            cmd_buffer.pipelineBarrier(
                vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
                vk::PipelineStageFlagBits::eComputeShader, {}, {}, {}, store_to_compute);

            vk::DescriptorSet dset = acquire_reinterpret_descriptor_set();

            vk::DescriptorImageInfo store_ii{ reinterpret_sampler, info.reinterpret_store_view, vk::ImageLayout::eGeneral };
            vk::DescriptorImageInfo cast_ii{ nullptr, casted->reinterpret_view, vk::ImageLayout::eGeneral };
            std::array<vk::WriteDescriptorSet, 2> writes;
            writes[0] = vk::WriteDescriptorSet{ .dstSet = dset, .dstBinding = 0, .dstArrayElement = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler };
            writes[0].setImageInfo(store_ii);
            writes[1] = vk::WriteDescriptorSet{ .dstSet = dset, .dstBinding = 1, .dstArrayElement = 0, .descriptorType = vk::DescriptorType::eStorageImage };
            writes[1].setImageInfo(cast_ii);
            state.device.updateDescriptorSets(writes, {});

            // Two layouts, chosen per consumer style:
            //  interleave=1: cast[2j] = lo word, cast[2j+1] = hi word of store texel j, for games that
            //    bind one wider view and select the word with UV offsets (paired with the shader-side
            //    UV re-anchor at resolution multipliers != 1).
            //  interleave=0: every column = word[half_index], for games that bind a separate
            //    byte-offset view per word and sample with plain UVs.
            ReinterpretPushConstants pc{
                .out_width = width,
                .out_height = height,
                .scaled_store_w = info.texture.width,
                .scaled_store_h = info.texture.height,
                .ratio = guard_ratio,
                .half_index = half_index,
                .interleave = cast_interleaves ? 1u : 0u
            };
            cmd_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, reinterpret_pipeline);
            cmd_buffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute, reinterpret_pipeline_layout, 0, dset, {});
            cmd_buffer.pushConstants(reinterpret_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
            cmd_buffer.dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
        } else {
            LOG_INFO_ONCE("Game is doing typeless copies");
            // We must use a transition buffer
            vk::DeviceSize buffer_size = stride_bytes * static_cast<size_t>(state.res_multiplier * align(height, 4)) + start_x * bytes_per_pixel_requested;
            if (!casted->transition_buffer.buffer || casted->transition_buffer.size < buffer_size) {
                // create or re-create the buffer
                state.frame().destroy_queue.add_buffer(casted->transition_buffer);
                casted->transition_buffer = vkutil::Buffer(buffer_size);
                casted->transition_buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc);
            }

            // copy the image to the buffer
            const uint32_t src_pixel_stride = static_cast<uint32_t>((info.stride_bytes / bytes_per_pixel_in_store) * state.res_multiplier);
            vk::BufferImageCopy copy_image_buffer{
                .bufferOffset = 0,
                .bufferRowLength = src_pixel_stride,
                .bufferImageHeight = height,
                .imageSubresource = vkutil::color_subresource_layer,
                .imageOffset = { 0,
                    static_cast<int32_t>(start_sourced_line),
                    0 },
                .imageExtent = { info.width, static_cast<uint32_t>(copy_height), 1 }
            };
            cmd_buffer.copyImageToBuffer(info.texture.image, vk::ImageLayout::eGeneral, casted->transition_buffer.buffer, copy_image_buffer);

            // the second copy reads what the first one wrote
            const vk::BufferMemoryBarrier transition_buffer_barrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = casted->transition_buffer.buffer,
                .offset = 0,
                .size = VK_WHOLE_SIZE
            };
            cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, {}, transition_buffer_barrier, {});

            // then the buffer to the image
            const uint32_t dst_pixel_stride = (stride_bytes / bytes_per_pixel_requested) * state.res_multiplier;
            copy_image_buffer
                .setBufferOffset(start_x * bytes_per_pixel_requested)
                .setBufferRowLength(dst_pixel_stride)
                .setImageOffset({ 0, 0, 0 })
                .setImageExtent({ static_cast<uint32_t>(copy_width), static_cast<uint32_t>(copy_height), 1 });
            cmd_buffer.copyBufferToImage(casted->transition_buffer.buffer, casted->texture.image, vk::ImageLayout::eTransferDstOptimal, copy_image_buffer);
        }
        if (casted->mip_view) {
            casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
            generate_mipmaps(casted->texture, casted->mip_levels);
        } else {
            // the casted texture is only ever sampled, the copy must be visible to the fragment shaders of this scene
            casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage);
        }

        return TextureLookupResult{
            (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
            casted->texture.layout,
            casted->texture.format,
            (casted->mip_view != nullptr) && !base_level_only,
            is_typeless_cast && casted->interleave_layout,
            cast_phase_hi,
            is_typeless_cast && !casted->interleave_layout && info.has_phase_view
        };
    } else {
        // the renderpass external dependencies should take care of the barrier
        const bool use_alternate = swizzle != info.swizzle || vk_format != info.texture.format;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(info.swizzle, swizzle));
        if (use_alternate)
            result.layout = vkutil::ImageLayout::ColorAttachmentReadWrite;
        return result;
    }
}

void VKSurfaceCache::set_stencil_address(MemState &mem, DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data) {
    if (info.surface.stencil_data == stencil_data)
        return;

    // This image may have the only copy of the stencil at the old address, and another one of that at the new address
    release_samples(state, mem, info.surface.stencil_data.address());
    release_samples(state, mem, stencil_data.address());
    stencil_address_lookup.erase(info.surface.stencil_data.address());
    info.surface.stencil_data = stencil_data;
    if (!stencil_data)
        return;
    DepthStencilSurfaceCacheInfo *&owner = stencil_address_lookup[stencil_data.address()];
    if (owner)
        owner->surface.stencil_data.reset();
    owner = &info;
}

SurfaceRetrieveResult VKSurfaceCache::retrieve_depth_stencil_for_framebuffer(MemState &mem, SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height) {
    // when writing we use the render target size which is already upscaled
    int32_t memory_width = static_cast<int32_t>(width / state.res_multiplier);
    int32_t memory_height = static_cast<int32_t>(height / state.res_multiplier);

    const SurfaceTiling tiling = (depth_stencil->get_type() == SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR) ? SurfaceTiling::Linear : SurfaceTiling::Tiled;

    // check if MSAA is used, the depth buffer is never downscaled
    if (target->multisample_mode != SCE_GXM_MULTISAMPLE_NONE)
        memory_height *= 2;
    if (target->multisample_mode == SCE_GXM_MULTISAMPLE_4X)
        memory_width *= 2;

    const bool is_stencil_only = depth_stencil->depth_data.address() == 0;
    DepthStencilSurfaceCacheInfo *cached_info = nullptr;

    if (!is_stencil_only) {
        auto it = depth_address_lookup.find(depth_stencil->depth_data.address());
        if (it != depth_address_lookup.end())
            cached_info = it->second;
    } else {
        auto it = stencil_address_lookup.find(depth_stencil->stencil_data.address());
        if (it != stencil_address_lookup.end())
            cached_info = it->second;
    }

    if (cached_info != nullptr) {
        // this the most recently used depth-stencil surface
        ds_surface_queue.set_as_mru(cached_info);

        bool need_remake = cached_info->texture.width < width
            || cached_info->texture.height < height
            || cached_info->stride_samples != depth_stencil->get_stride()
            || cached_info->tiling != tiling;

        if (!need_remake) {
            // The same depth can come with stencil at another address
            if (!is_stencil_only)
                set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);
            else if (depth_stencil->force_load)
                store_skipped_samples(state, mem, cached_info->surface.depth_data.address());
            else // The scene clears the depth of the image too
                release_samples(state, mem, cached_info->surface.depth_data.address());
            return {
                cached_info->texture.view,
                &cached_info->texture
            };
        }
    } else {
        // retrieve a new depth stencil
        cached_info = ds_surface_queue.get_lru();
    }

    if (cached_info->texture.image) {
        // The image may be the only copy of its last scene
        release_samples(state, mem, cached_info->surface.depth_data.address());
        release_samples(state, mem, cached_info->surface.stencil_data.address());
    }

    // erase it if it was used previously
    if (cached_info->surface.depth_data)
        depth_address_lookup.erase(cached_info->surface.depth_data.address());
    if (cached_info->texture.image)
        destroy_surface(*cached_info);

    // update the lookup info
    ds_surface_queue.set_as_mru(cached_info);
    cached_info->has_stored_data = depth_stencil->force_store;
    if (depth_stencil->depth_data)
        depth_address_lookup[depth_stencil->depth_data.address()] = cached_info;
    set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);

    cached_info->surface = *depth_stencil;
    cached_info->memory_width = memory_width;
    cached_info->memory_height = memory_height;
    cached_info->multisample_mode = target->multisample_mode;
    cached_info->stride_samples = depth_stencil->get_stride();
    cached_info->tiling = tiling;

    uint32_t bytes_per_sample;
    switch (depth_stencil->get_format()) {
    case SCE_GXM_DEPTH_STENCIL_FORMAT_S8:
        bytes_per_sample = 1;
        break;
    case SCE_GXM_DEPTH_STENCIL_FORMAT_D16:
        bytes_per_sample = 2;
        break;
    default:
        bytes_per_sample = 4;
        break;
    }
    cached_info->total_bytes = bytes_per_sample * depth_stencil->get_stride() * memory_height;

    vkutil::Image &image = cached_info->texture;

    // use prerender cmd in case we read from the depth buffer (although I really doubt this could happen)
    VKContext *context = reinterpret_cast<VKContext *>(state.context);
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;

    image.width = width;
    image.height = height;
    image.format = state.deep_stencil_use;
    image.layout = vkutil::ImageLayout::Undefined;
    image.init_image(vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled);

    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    vk::ClearDepthStencilValue clear_value{
        .depth = 1.0,
        .stencil = 0
    };
    cmd_buffer.clearDepthStencilImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_value, vkutil::ds_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);

    return {
        image.view,
        &image
    };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_depth_stencil_as_texture(const SceGxmTexture &texture, TextureViewport *texture_viewport) {
    SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    bool can_be_depth = false;
    bool can_be_stencil = false;

    uint32_t bytes_per_sample = 4;
    switch (base_format) {
        // 8bit stencil
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        bytes_per_sample = 1;
        can_be_stencil = true;
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        bytes_per_sample = 2;
        [[fallthrough]];
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
        can_be_depth = true;
        break;
    default:
        break;
    }
    int32_t memory_width = gxm::get_width(texture);
    int32_t memory_height = gxm::get_height(texture);

    SurfaceTiling tiling;
    uint32_t stride_samples;

    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR:
        tiling = SurfaceTiling::Linear;
        stride_samples = align(memory_width, 8);
        break;
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        tiling = SurfaceTiling::Linear;
        stride_samples = (gxm::get_stride_in_bytes(texture) * 8) / gxm::bits_per_pixel(base_format);
        break;
    case SCE_GXM_TEXTURE_TILED:
        tiling = SurfaceTiling::Tiled;
        stride_samples = align(memory_width, 32);
        break;
    default:
        // a depth/stencil is never swizzled
        return std::nullopt;
    }

    if (stride_samples % 32 != 0)
        // a depth/stencil always has a stride which is a multiple of the tile size
        return std::nullopt;

    // take upscaling into account
    uint32_t width = static_cast<uint32_t>(memory_width * state.res_multiplier);
    uint32_t height = static_cast<uint32_t>(memory_height * state.res_multiplier);
    uint32_t total_bytes = bytes_per_sample * stride_samples * memory_height;

    const uint32_t address = texture.data_addr << 2;
    uint32_t surface_address = 0;
    DepthStencilSurfaceCacheInfo *found_info = nullptr;

    if (can_be_depth) {
        // get the first depth surface with an address lower or equal to address
        auto it = depth_address_lookup.upper_bound(address);
        if (it != depth_address_lookup.begin()) {
            --it;

            // the texture must be contained entirely in the depth surface
            if (address + total_bytes <= it->first + it->second->total_bytes) {
                surface_address = it->first;
                found_info = it->second;
            }
        }
    }
    if (!found_info && can_be_stencil) {
        // get the first stencil surface with an address lower or equal to address
        auto it = stencil_address_lookup.upper_bound(address);
        if (it != stencil_address_lookup.begin()) {
            --it;

            // note: we don't support sampling the stencil from a D24S8 depth-stencil
            // so we can assume any stencil uses only 1 byte per sample
            uint32_t surface_bytes = it->second->stride_samples * it->second->memory_height * 1;

            // the texture must be contained entirely in the stencil surface
            if (address + total_bytes <= it->first + surface_bytes) {
                surface_address = it->first;
                found_info = it->second;
            }
        }
    }

    if (found_info == nullptr)
        return std::nullopt;

    DepthStencilSurfaceCacheInfo &cached_info = *found_info;
    if (tiling != cached_info.tiling || stride_samples != cached_info.stride_samples)
        return std::nullopt;

    // we sample from it, set the surface as most recently used
    ds_surface_queue.set_as_mru(found_info);

    // take MSAA into account
    if (cached_info.multisample_mode != SCE_GXM_MULTISAMPLE_NONE)
        height /= 2;
    if (cached_info.multisample_mode == SCE_GXM_MULTISAMPLE_4X)
        width /= 2;

    const bool is_stencil = can_be_stencil;

    const uint32_t delta_samples = (address - surface_address) / bytes_per_sample;
    uint32_t delta_col_samples = delta_samples % stride_samples;
    uint32_t delta_row_samples = delta_samples / stride_samples;

    vk::ImageView ds_attachment = reinterpret_cast<VKContext *>(state.context)->current_ds_view;
    const bool reading_ds_attachment = cached_info.texture.view == ds_attachment;
    const bool same_dimension = memory_width == cached_info.memory_width
        && memory_height == cached_info.memory_height
        && delta_col_samples == 0
        && delta_row_samples == 0;

    if (!reading_ds_attachment && (state.features.use_texture_viewport || same_dimension)) {
        // we can just sample from the surface itself

        // we must create a new read-only view if it is not already present
        vk::ImageView &img_view = is_stencil ? cached_info.stencil_view : cached_info.depth_view;
        if (!img_view) {
            vk::ImageSubresourceRange range = vkutil::ds_subresource_range;
            range.aspectMask = is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
            vk::ImageViewCreateInfo view_info{
                .image = cached_info.texture.image,
                .viewType = vk::ImageViewType::e2D,
                .format = state.deep_stencil_use,
                .components = {},
                .subresourceRange = range
            };
            img_view = state.device.createImageView(view_info);
        }

        const float inv_surface_width = 1 / static_cast<float>(cached_info.memory_width);
        const float inv_surface_height = 1 / static_cast<float>(cached_info.memory_height);
        if (state.features.use_texture_viewport) {
            texture_viewport->offset = {
                delta_col_samples * inv_surface_width,
                delta_row_samples * inv_surface_height
            };
            texture_viewport->ratio = {
                memory_width * inv_surface_width,
                memory_height * inv_surface_height
            };
        }

        return TextureLookupResult{
            img_view,
            vkutil::ImageLayout::DepthStencilReadOnly,
            state.deep_stencil_use
        };
    }

    const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

    int read_surface_idx = -1;
    for (int i = 0; i < cached_info.read_surfaces.size(); i++) {
        auto &read_surface = cached_info.read_surfaces[i];
        if (read_surface.depth_view.width == width
            && read_surface.depth_view.height == height
            && read_surface.delta_row == delta_row_samples
            && read_surface.delta_col == delta_col_samples) {
            read_surface_idx = i;
            break;
        }
    }

    if (read_surface_idx == -1) {
        // no compatible read surface found

        DepthSurfaceView read_only{
            .depth_view = vkutil::Image(width, height, state.deep_stencil_use),
            .scene_timestamp = 0,
            .delta_col = delta_col_samples,
            .delta_row = delta_row_samples,
        };
        read_only.depth_view.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        // we want a texture view with only the depth or stencil aspect bit
        // TODO: not efficient
        state.device.destroy(read_only.depth_view.view);
        read_only.depth_view.view = nullptr;

        read_surface_idx = cached_info.read_surfaces.size();
        cached_info.read_surfaces.emplace_back(std::move(read_only));
    }

    DepthSurfaceView &read_only = cached_info.read_surfaces[read_surface_idx];
    vkutil::Image &img_view = is_stencil ? read_only.stencil_view : read_only.depth_view;

    if (!img_view.view) {
        vk::ImageSubresourceRange range = vkutil::ds_subresource_range;
        range.aspectMask = is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
        vk::ImageViewCreateInfo view_info{
            .image = read_only.depth_view.image,
            .viewType = vk::ImageViewType::e2D,
            .format = state.deep_stencil_use,
            .components = {},
            .subresourceRange = range
        };
        img_view.view = state.device.createImageView(view_info);
        img_view.layout = vkutil::ImageLayout::SampledImage;
    }

    // copy the depth stencil only once per scene
    if (read_only.scene_timestamp == scene_timestamp)
        return TextureLookupResult{
            img_view.view,
            img_view.layout,
            img_view.format
        };

    read_only.scene_timestamp = scene_timestamp;

    // use prerender cmd as we can't copy an image or use pipeline barriers in a render pass
    VKContext *context = reinterpret_cast<VKContext *>(state.context);
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;

    delta_row_samples *= state.res_multiplier;
    delta_col_samples *= state.res_multiplier;

    read_only.depth_view.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);

    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
    vk::ImageSubresourceLayers layers = vkutil::color_subresource_layer;
    layers.aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
    vk::ImageCopy image_copy{
        .srcSubresource = layers,
        .srcOffset = { static_cast<int>(delta_col_samples), static_cast<int>(delta_row_samples), 0 },
        .dstSubresource = layers,
        .dstOffset = { 0, 0, 0 },
        .extent = { std::min(width, cached_info.texture.width - delta_col_samples), std::min(height, cached_info.texture.height - delta_row_samples), 1U }
    };
    cmd_buffer.copyImage(cached_info.texture.image, vk::ImageLayout::eTransferSrcOptimal, read_only.depth_view.image, vk::ImageLayout::eTransferDstOptimal, image_copy);

    // transition back
    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    read_only.depth_view.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage, vkutil::ds_subresource_range);

    return TextureLookupResult{
        img_view.view,
        img_view.layout,
        img_view.format
    };
}

static Framebuffer empty_framebuffer{};
Framebuffer &VKSurfaceCache::retrieve_framebuffer_handle(MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
    vk::RenderPass standard_render_pass, vk::RenderPass interlock_render_pass, vk::ImageView &color_view, vk::ImageView &ds_view) {
    if (!target) {
        LOG_ERROR("Unable to retrieve framebuffer with no active render target!");
        return empty_framebuffer;
    }

    if (!color && !depth_stencil)
        LOG_ERROR_ONCE("Depth stencil and color surface are both null!");

    // might get modified by retrieve_color_surface_for_framebuffer
    state.pipeline_cache.can_use_deferred_compilation = true;

    // First retrieve separately the color surface and ds surface
    SurfaceRetrieveResult color_result;
    SurfaceRetrieveResult ds_result;

    if (color) {
        color_result = retrieve_color_surface_for_framebuffer(mem, color);
    } else {
        // no cached surface is written by this scene
        rendered_surface = nullptr;
        target->ensure_color(static_cast<VKContext *>(state.context)->prerender_cmd);
        color_result.view = target->color.view;
        color_result.base_image = &target->color;
    }

    if (depth_stencil) {
        ds_result = retrieve_depth_stencil_for_framebuffer(mem, depth_stencil, target->width, target->height);
    } else {
        ds_result.view = target->depthstencil.view;
        ds_result.base_image = &target->depthstencil;
    }

    color_view = color_result.view;
    ds_view = ds_result.view;

    std::pair<vk::ImageView, vk::ImageView> key = { color_view, ds_view };
    auto it = framebuffer_array.find(key);

    if (it != framebuffer_array.end()) {
        // we already created a framebuffer for this pair
        return it->second;
    }

    // make the framebuffer as big as possible
    const uint32_t framebuffer_width = std::min(color_result.base_image->width, ds_result.base_image->width);
    const uint32_t framebuffer_height = std::min(color_result.base_image->height, ds_result.base_image->height);

    vk::FramebufferCreateInfo fb_info{
        .renderPass = standard_render_pass,
        .width = framebuffer_width,
        .height = framebuffer_height,
        .layers = 1
    };
    vk::ImageView attachments[] = { color_result.view, ds_result.view };
    fb_info.setAttachments(attachments);
    vk::Framebuffer fb_standard = state.device.createFramebuffer(fb_info);

    vk::Framebuffer fb_interlock = nullptr;
    if (state.features.support_shader_interlock) {
        // we also need to create the framebuffer for shader interlock
        fb_info.renderPass = interlock_render_pass;
        fb_info.pAttachments = &attachments[1];
        fb_info.attachmentCount = 1;
        fb_interlock = state.device.createFramebuffer(fb_info);
    }

    return (framebuffer_array[key] = { fb_standard, fb_interlock, color_result.base_image, { framebuffer_width, framebuffer_height } });
}

vkutil::Image &VKSurfaceCache::prepare_blit_image(vk::CommandBuffer cmd_buffer, ColorSurfaceCacheInfo &info) {
    if (!info.blit_image) {
        info.blit_image = std::make_unique<vkutil::Image>();
        info.blit_image->format = info.texture.format;
        info.blit_image->width = info.original_width;
        info.blit_image->height = info.original_height;
        info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        info.blit_image->transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
    } else {
        info.blit_image->transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
    }
    return *info.blit_image;
}

std::unique_ptr<ReadbackBuffer> VKSurfaceCache::take_readback_buffer(size_t size) {
    if (std::unique_ptr<ReadbackBuffer> buffer = state.readback_buffers.take(size))
        return buffer;
    auto readback = std::make_unique<VKReadbackBuffer>();
    readback->capacity = size;
    readback->buffer = vkutil::Buffer(size);
    readback->buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_readback_alloc);
    return readback;
}

bool VKSurfaceCache::load_color_surface(MemState &mem, ColorSurfaceCacheInfo &info, const SurfaceDesc &surface) {
    const HostPixels pixels = get_host_pixels(info);
    if (!can_store_color_surface(surface.format, pixels))
        return false;

    const uint32_t row_bytes = surface.width * host_bytes_per_pixel(info.format, pixels);
    TextureStagingBuffer &staging = state.texture_cache.take_staging_buffer(row_bytes * surface.height);
    renderer::load_color_surface(surface, Ptr<const uint8_t>(surface.address).get(mem), pixels,
        static_cast<uint8_t *>(staging.buffer.mapped_data) + staging.used_so_far, row_bytes, { 0, 0, surface.width, surface.height });
    vk::BufferImageCopy copy{
        .bufferOffset = staging.used_so_far,
        .bufferRowLength = surface.width,
        .bufferImageHeight = surface.height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageExtent = { surface.width, surface.height, 1 }
    };
    staging.used_so_far += row_bytes * surface.height;

    const vk::CommandBuffer cmd_buffer = static_cast<VKContext *>(state.context)->prerender_cmd;
    // The scenes before are done with the image
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, drawn, {}, {});

    if (state.res_multiplier == 1.0f) {
        cmd_buffer.copyBufferToImage(staging.buffer.buffer, info.texture.image, vk::ImageLayout::eGeneral, copy);
    } else {
        vkutil::Image &blit_image = prepare_blit_image(cmd_buffer, info);
        cmd_buffer.copyBufferToImage(staging.buffer.buffer, blit_image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);

        const int32_t width = static_cast<int32_t>(surface.width);
        const int32_t height = static_cast<int32_t>(surface.height);
        const vk::ImageBlit blit{
            .srcSubresource = vkutil::color_subresource_layer,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ width, height, 1 } },
            .dstSubresource = vkutil::color_subresource_layer,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width * state.res_multiplier), static_cast<int32_t>(height * state.res_multiplier), 1 } },
        };
        cmd_buffer.blitImage(blit_image.image, vk::ImageLayout::eTransferSrcOptimal, info.texture.image, vk::ImageLayout::eGeneral, blit, vk::Filter::eNearest);
    }

    const vk::MemoryBarrier loaded{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, loaded, {}, {});

    // The pixels have the component order of this scene now. The textures cast from the image have the old pixels and order.
    info.swizzle = color::translate_swizzle(surface.format);
    info.mipmap_scene = 0;
    destroy_casted_textures(info);
    return true;
}

void VKSurfaceCache::start_color_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store) {
    // prepare_color_store() found it
    ColorSurfaceCacheInfo &surface = *color_address_lookup.find(store.surface.address)->second;

    vk::Image image_to_copy = surface.texture.image;
    vk::ImageLayout image_layout = vk::ImageLayout::eGeneral;

    // The draws, through the attachment or as a storage image with shader interlock, are done before the blit or the copy reads the surface
    const vk::MemoryBarrier stored{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader, vk::PipelineStageFlagBits::eTransfer,
        {}, stored, {}, {});

    // The surface can be smaller than the image it is kept in
    const uint32_t width = std::min<uint32_t>(store.surface.width, surface.original_width);
    const uint32_t height = std::min<uint32_t>(store.surface.height, surface.original_height);

    if (state.res_multiplier != 1.0f) {
        // scale back the image using a blit command first
        vkutil::Image &blit_image = prepare_blit_image(cmd_buffer, surface);

        vk::ImageBlit blit{
            .srcSubresource = vkutil::color_subresource_layer,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width * state.res_multiplier), static_cast<int32_t>(height * state.res_multiplier), 1 } },
            .dstSubresource = vkutil::color_subresource_layer,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width), static_cast<int32_t>(height), 1 } },
        };
        // Apply nearest filter for the time being, linear might be better if we have no data in the texture tho
        cmd_buffer.blitImage(image_to_copy, image_layout, blit_image.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);

        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);
        image_to_copy = blit_image.image;
        image_layout = vk::ImageLayout::eTransferSrcOptimal;
    }

    const uint32_t pixel_bytes = host_bytes_per_pixel(surface.format, store.pixels);

    vk::Buffer buffer;
    uint32_t offset = 0;
    uint32_t row_pixels = store.surface.stride;
    // The GPU must not write to the memory before the queued work that uses it. With the DoubleBuffer method, a queued transfer
    // may read an earlier store, whose pixels are still in the copy of the memory.
    const bool can_write_mapping = !state.completions.cpu_uses(store.surface.address, store.surface.end());
    if (is_stored_as_is(store.surface, store.pixels) && state.features.enable_memory_mapping && can_write_mapping)
        std::tie(buffer, offset) = state.get_matching_mapping(Ptr<void>(store.surface.address));

    if (buffer) {
        // The GPU writes to the memory the guest mapped, or to its copy with the DoubleBuffer method
        store.row_bytes = row_pixels * pixel_bytes;
        if (state.mapping_method == MappingMethod::DoubleBuffer)
            store.mapped = state.get_mapped_pointer(store.surface.address, store.surface.end() - store.surface.address);
    } else {
        row_pixels = store.surface.width;
        store.row_bytes = row_pixels * pixel_bytes;
        const size_t size = static_cast<size_t>(store.row_bytes) * store.surface.height;
        store.buffer = take_readback_buffer(size);
        buffer = static_cast<const VKReadbackBuffer &>(*store.buffer).buffer.buffer;
    }

    const vk::BufferImageCopy copy{
        .bufferOffset = offset,
        .bufferRowLength = row_pixels,
        .bufferImageHeight = store.surface.height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1 }
    };
    cmd_buffer.copyImageToBuffer(image_to_copy, image_layout, buffer, copy);

    // The copy is done before anything uses the surface or the buffer again: the next draws, copies, reads of the memory as vertices or indices, and the CPU
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, copied, {}, {});
}

std::optional<SurfaceStore> VKSurfaceCache::prepare_color_store(const SurfaceDesc &surface) {
    const auto it = color_address_lookup.find(surface.address);
    if (it == color_address_lookup.end() || it->second->format != gxm::get_base_format(surface.format))
        return std::nullopt;

    const HostPixels pixels = get_host_pixels(*it->second);
    if (!can_store_color_surface(surface.format, pixels))
        return std::nullopt;

    state.surface_writes.mark_stored(surface);
    return SurfaceStore{ .surface = surface, .pixels = pixels, .tracking = state.surface_writes.get_tracking(surface.address) };
}

DepthStencilSurfaceCacheInfo *VKSurfaceCache::find_samples(const SurfaceDesc &surface) const {
    const auto &lookup = surface.has_depth() ? depth_address_lookup : stencil_address_lookup;
    const auto it = lookup.find(surface.address);
    return it == lookup.end() ? nullptr : it->second;
}

std::optional<SurfaceStore> VKSurfaceCache::prepare_samples_store(const SurfaceDesc &surface) {
    if (!find_samples(surface))
        return std::nullopt;

    return SurfaceStore{ .surface = surface };
}

void VKSurfaceCache::start_samples_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store) {
    const SurfaceDesc &surface = store.surface;
    // prepare_samples_store() found it
    DepthStencilSurfaceCacheInfo &info = *find_samples(surface);
    vkutil::Image *image = &info.texture;

    // The draws are done before the blit or the copy reads the samples
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests, vk::PipelineStageFlagBits::eAllCommands, {}, drawn, {}, {});
    info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);

    if (state.res_multiplier != 1.0f) {
        if (!info.blit_image) {
            // The size of the image was rounded down, this fits every surface it can be for
            info.blit_image = std::make_unique<vkutil::Image>(static_cast<uint32_t>(std::ceil((info.texture.width + 1) / state.res_multiplier)),
                static_cast<uint32_t>(std::ceil((info.texture.height + 1) / state.res_multiplier)), info.texture.format);
            info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        }
        info.blit_image->transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);

        const vk::ImageSubresourceLayers layers{ vkutil::ds_subresource_range.aspectMask, 0, 0, 1 };
        const vk::ImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width * state.res_multiplier), static_cast<int32_t>(surface.height * state.res_multiplier), 1 } },
            .dstSubresource = layers,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width), static_cast<int32_t>(surface.height), 1 } },
        };
        cmd_buffer.blitImage(info.texture.image, vk::ImageLayout::eTransferSrcOptimal, info.blit_image->image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
        info.blit_image->transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
        image = info.blit_image.get();
    }

    store.buffer = take_readback_buffer(host_samples_size(surface));
    const vk::Buffer buffer = static_cast<const VKReadbackBuffer &>(*store.buffer).buffer.buffer;
    if (surface.has_depth()) {
        const vk::BufferImageCopy copy{
            .bufferRowLength = surface.width,
            .imageSubresource = { vk::ImageAspectFlagBits::eDepth, 0, 0, 1 },
            .imageExtent = { surface.width, surface.height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image->image, vk::ImageLayout::eTransferSrcOptimal, buffer, copy);
    }
    if (surface.has_stencil()) {
        const vk::BufferImageCopy copy{
            .bufferOffset = host_stencil_offset(surface),
            .bufferRowLength = host_stencil_row_bytes(surface),
            .imageSubresource = { vk::ImageAspectFlagBits::eStencil, 0, 0, 1 },
            .imageExtent = { surface.width, surface.height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image->image, vk::ImageLayout::eTransferSrcOptimal, buffer, copy);
    }

    info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    // The copy is done before the next draws use the image and the CPU reads the buffer
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, copied, {}, {});
}

void VKSurfaceCache::destroy_associated_framebuffers(const VKRenderTarget *render_target) {
    if (!render_target)
        return;

    destroy_framebuffers(render_target->color.view);
    destroy_framebuffers(render_target->depthstencil.view);
}

vk::ImageView VKSurfaceCache::sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t pitch, Viewport &viewport) {
    // get closest surface with an address below address
    auto ite = color_address_lookup.upper_bound(address.address());
    if (ite == color_address_lookup.begin()) {
        return nullptr;
    }
    --ite;

    ColorSurfaceCacheInfo &info = *ite->second;
    if (info.data.address() + info.total_bytes <= address.address())
        // they do not overlap
        return nullptr;

    if (info.stride_bytes == pitch * 4) {
        // In assumption the format is RGBA8
        const size_t data_delta = address.address() - ite->first;
        uint32_t limited_height = viewport.height;
        if ((data_delta % (pitch * 4)) == 0) {
            uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / (pitch * 4)) * state.res_multiplier);
            if ((start_sourced_line + viewport.height) > info.height) {
                // Sometimes the surface is just missing a little bit of lines
                if (start_sourced_line < info.height) {
                    // Just limit the height and display it
                    limited_height = info.height - start_sourced_line;
                } else {
                    LOG_ERROR("Trying to present non-existent segment in cached color surface!");
                    return nullptr;
                }
            }

            // Compute position in texture
            viewport.offset_x = 0;
            viewport.offset_y = start_sourced_line;
            viewport.width = std::min(viewport.width, static_cast<uint32_t>(info.width));
            viewport.height = limited_height;
            viewport.texture_width = info.width;
            viewport.texture_height = info.height;

            if (info.swizzle == vkutil::rgba_mapping && info.texture.format == vk::Format::eR8G8B8A8Unorm)
                return info.texture.view;

            // the right swizzle and without gamma correction
            return retrieve_alternate_view(info, vk::Format::eR8G8B8A8Unorm, vkutil::color_to_texture_swizzle(info.swizzle, vkutil::rgba_mapping), 1, false);
        }
    }

    return nullptr;
}

std::vector<uint32_t> VKSurfaceCache::dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch) {
    // get closest surface with an address below address
    auto ite = color_address_lookup.upper_bound(address.address());
    if (ite == color_address_lookup.begin()) {
        return {};
    }
    --ite;

    const ColorSurfaceCacheInfo &info = *ite->second;

    const uint32_t data_delta = address.address() - ite->first;
    const uint32_t pitch_byte = pitch * 4;
    if (info.stride_bytes != pitch_byte || data_delta % pitch_byte != 0)
        return {};

    const uint32_t line_delta = static_cast<uint32_t>((data_delta / pitch_byte) * state.res_multiplier);
    if (line_delta >= info.height)
        return {};

    const uint32_t real_height = std::min(height, info.height - line_delta);
    // the frame can be wider than the surface, only copy what the surface has
    const uint32_t copy_width = std::min(width, static_cast<uint32_t>(info.width));

    // a stretched frame can be huge once multiplied by the resolution, don't take a screenshot of it
    constexpr size_t MAX_DUMP_BYTES = 1ull << 30;
    const size_t pixel_count = static_cast<size_t>(width) * height;
    const size_t byte_count = pixel_count * 4;
    if (byte_count > MAX_DUMP_BYTES)
        return {};

    std::vector<uint32_t> frame(pixel_count, 0);

    // we need a temporary buffer and command buffer for this
    // this is a raii buffer, it will be destroyed at the end of this function
    vkutil::Buffer temp_buff(byte_count);
    temp_buff.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_mapped_alloc);
    if (!temp_buff.mapped_data)
        return {};
    // the parts the copy doesn't write must not be left uninitialized
    memset(temp_buff.mapped_data, 0, byte_count);
    vk::CommandBuffer cmd_buffer = vkutil::create_single_time_command(state.device, state.general_command_pool);

    // layout is general, we can directly copy from it
    vk::BufferImageCopy image_copy{
        .bufferOffset = 0,
        .bufferRowLength = width,
        .bufferImageHeight = height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageOffset = { 0, static_cast<int>(line_delta), 0 },
        .imageExtent = { copy_width, real_height, 1 }
    };
    cmd_buffer.copyImageToBuffer(info.texture.image, vk::ImageLayout::eGeneral, temp_buff.buffer, image_copy);

    // this will cause a waitIdle, not an issue
    {
        std::lock_guard<std::mutex> lock(state.queue_mutex);
        vkutil::end_single_time_command(state.device, state.general_queue, state.general_command_pool, cmd_buffer);
    }

    memcpy(frame.data(), temp_buff.mapped_data, byte_count);

    return frame;
}

bool VKSurfaceCache::begin_depth_stencil_scene(const SceGxmDepthStencilSurface &surface) {
    const bool is_stencil_only = surface.depth_data.address() == 0;
    DepthStencilSurfaceCacheInfo *cached_info = nullptr;
    if (!is_stencil_only) {
        auto it = depth_address_lookup.find(surface.depth_data.address());
        if (it != depth_address_lookup.end())
            cached_info = it->second;
    } else {
        auto it = stencil_address_lookup.find(surface.stencil_data.address());
        if (it != stencil_address_lookup.end())
            cached_info = it->second;
    }
    if (!cached_info)
        return false;

    return resolve_depth_stencil_load(cached_info->has_stored_data, surface);
}


void VKSurfaceCache::ensure_reinterpret_pipeline() {
    if (reinterpret_pipeline)
        return;

    const fs::path shader_path = state.static_assets / "shaders-builtin/vulkan" / "surface_cast_reinterpret.comp.spv";
    reinterpret_shader = vkutil::load_shader(state.device, shader_path);

    // point sampler used only so the shader can texelFetch the store
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge
    };
    reinterpret_sampler = state.device.createSampler(sampler_info);

    std::array<vk::DescriptorSetLayoutBinding, 2> bindings{};
    bindings[0] = vk::DescriptorSetLayoutBinding{
        .binding = 0,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute
    };
    bindings[1] = vk::DescriptorSetLayoutBinding{
        .binding = 1,
        .descriptorType = vk::DescriptorType::eStorageImage,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute
    };
    vk::DescriptorSetLayoutCreateInfo layout_info{};
    layout_info.setBindings(bindings);
    reinterpret_desc_layout = state.device.createDescriptorSetLayout(layout_info);

    vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(ReinterpretPushConstants)
    };
    vk::PipelineLayoutCreateInfo pl_info{};
    pl_info.setSetLayouts(reinterpret_desc_layout);
    pl_info.setPushConstantRanges(push_range);
    reinterpret_pipeline_layout = state.device.createPipelineLayout(pl_info);

    vk::PipelineShaderStageCreateInfo stage{
        .stage = vk::ShaderStageFlagBits::eCompute,
        .module = reinterpret_shader,
        .pName = "main"
    };
    vk::ComputePipelineCreateInfo pipeline_info{
        .stage = stage,
        .layout = reinterpret_pipeline_layout
    };
    reinterpret_pipeline = state.device.createComputePipeline(nullptr, pipeline_info).value;
}

vk::DescriptorSet VKSurfaceCache::acquire_reinterpret_descriptor_set() {
    ReinterpretDescriptorSlot &slot = reinterpret_desc_slots[state.current_frame_idx];

    // new_frame() waits for this slot's fences and resets its command pools before the slot is
    // reused, so the descriptor sets of the previous frame are no longer read by any dispatch.
    if (slot.frame_timestamp != state.frame_timestamp) {
        for (vk::DescriptorPool pool : slot.pools)
            state.device.destroyDescriptorPool(pool);
        slot.pools.clear();
        slot.sets.clear();
        slot.next = 0;
        slot.frame_timestamp = state.frame_timestamp;
    }

    if (slot.next == slot.sets.size()) {
        constexpr uint32_t BATCH = 64;
        std::array<vk::DescriptorPoolSize, 2> pool_sizes{
            vk::DescriptorPoolSize{ vk::DescriptorType::eCombinedImageSampler, BATCH },
            vk::DescriptorPoolSize{ vk::DescriptorType::eStorageImage, BATCH }
        };
        vk::DescriptorPoolCreateInfo pool_info{ .maxSets = BATCH };
        pool_info.setPoolSizes(pool_sizes);
        vk::DescriptorPool pool = state.device.createDescriptorPool(pool_info);
        slot.pools.push_back(pool);

        std::vector<vk::DescriptorSetLayout> layouts(BATCH, reinterpret_desc_layout);
        vk::DescriptorSetAllocateInfo alloc_info{ .descriptorPool = pool };
        alloc_info.setSetLayouts(layouts);
        std::vector<vk::DescriptorSet> sets = state.device.allocateDescriptorSets(alloc_info);
        slot.sets.insert(slot.sets.end(), sets.begin(), sets.end());
    }

    return slot.sets[slot.next++];
}

} // namespace renderer::vulkan

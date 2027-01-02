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
#include <renderer/surface_tracking.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <vkutil/vkutil.h>

#include <vulkan/vulkan_format_traits.hpp>

#include <array>
#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace renderer::vulkan {

// What a copy of the image of a surface holds
static HostPixels get_host_pixels(const ColorSurfaceCacheInfo &info) {
    const SceGxmColorBaseFormat format = info.surface.base_format();
    if (get_image_format(info.surface.format) != format)
        return can_store_color_surface(info.surface.format, HostPixels::Rgba8) ? HostPixels::Rgba8 : HostPixels::Rg16;
    const bool is_rgba8 = info.texture.format == vk::Format::eR8G8B8A8Unorm || info.texture.format == vk::Format::eR8G8B8A8Srgb;
    if (is_rgba8 && format != SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8)
        return HostPixels::Rgba8;
    if (info.texture.format == vk::Format::eR16G16B16A16Sfloat && format != SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16)
        return HostPixels::Rgba16f;
    return HostPixels::Guest;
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
        destroy_queue.add(casted.mip_view);
        destroy_queue.add_image(casted.texture);
    }
    info.casted_textures.clear();
}

void VKSurfaceCache::destroy_surface(ColorSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    state.surface_writes.remove_image(info.surface.address);

    // don't forget to destroy in the right order
    destroy_casted_textures(info);
    destroy_queue.add(info.a1rgb5_pool);
    info.a1rgb5_set = nullptr;
    if (info.a1rgb5_copy) {
        destroy_queue.add_image(*info.a1rgb5_copy);
        info.a1rgb5_copy.reset();
    }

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
    destroy_queue.add(info.mip_view);

    destroy_framebuffers(info.texture.view);
    destroy_queue.add_image(info.texture);
}

void VKSurfaceCache::destroy_surface(DepthStencilSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    for (auto &read_only : info.read_surfaces) {
        for (auto &view : read_only.views)
            destroy_queue.add(view.view);
        destroy_queue.add_image(read_only.image);
    }
    info.read_surfaces.clear();

    if (info.blit_image) {
        destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }

    for (auto &view : info.views)
        destroy_queue.add(view.view);
    info.views.clear();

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
            if (casted.mip_view)
                state.device.destroy(casted.mip_view);
            casted.texture.destroy();
        }
        info.casted_textures.clear();

        for (const auto &alternate : info.alternate_views)
            state.device.destroy(alternate.view);
        info.alternate_views.clear();
        if (info.mip_view) {
            state.device.destroy(info.mip_view);
            info.mip_view = nullptr;
        }
        if (info.gamma_view) {
            state.device.destroy(info.gamma_view);
            info.gamma_view = nullptr;
        }
        state.device.destroy(info.a1rgb5_pool);
        info.a1rgb5_pool = nullptr;
        info.a1rgb5_set = nullptr;
        info.a1rgb5_copy.reset();

        if (info.blit_image)
            info.blit_image->destroy();

        info.texture.destroy();
    }

    state.device.destroy(a1rgb5_pipeline);
    state.device.destroy(a1rgb5_pipeline_layout);
    state.device.destroy(a1rgb5_set_layout);
    a1rgb5_pipeline = nullptr;
    a1rgb5_pipeline_layout = nullptr;
    a1rgb5_set_layout = nullptr;

    for (auto &item : ds_surface_queue.items) {
        auto &info = item.content;
        for (auto &read_surface : info.read_surfaces) {
            for (const auto &view : read_surface.views)
                state.device.destroy(view.view);
            read_surface.image.destroy();
        }
        info.read_surfaces.clear();

        for (const auto &view : info.views)
            state.device.destroy(view.view);
        info.views.clear();

        if (info.blit_image)
            info.blit_image->destroy();

        info.texture.destroy();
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

vk::ImageView VKSurfaceCache::retrieve_depth_stencil_view(vk::Image image, std::vector<DepthStencilView> &views, vk::ImageAspectFlags aspect, vk::ComponentMapping mapping) {
    for (const auto &view : views) {
        if (view.aspect == aspect && view.mapping == mapping)
            return view.view;
    }

    vk::ImageSubresourceRange range = vkutil::ds_subresource_range;
    range.aspectMask = aspect;
    const vk::ImageViewCreateInfo view_info{
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = state.deep_stencil_use,
        .components = mapping,
        .subresourceRange = range
    };
    const vk::ImageView view = state.device.createImageView(view_info);
    views.push_back({ view, aspect, mapping });
    return view;
}

void VKSurfaceCache::init_color_surface_image(vkutil::Image &image, bool storage, uint32_t mip_levels) {
    // we might have to create a non-srgb/linear view later if this surface is used for presentation
    const bool need_mutable = (image.format == vk::Format::eR8G8B8A8Unorm || image.format == vk::Format::eR8G8B8A8Srgb);
    const vk::ImageCreateFlags image_create_flags = need_mutable ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags();
    const void *image_info_pNext = nullptr;
    if (support_image_format_specifier && need_mutable) {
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

// Defer A1RGB5 packing until the last draw so blends within the scene keep their 8-bit values.
void VKSurfaceCache::resolve_a1rgb5(VKContext &context) {
    if (!rendered_surface)
        return;
    ColorSurfaceCacheInfo &info = *rendered_surface;
    const auto &image = info.texture;
    if (image.format != vk::Format::eR8G8B8A8Unorm && image.format != vk::Format::eR8G8B8A8Srgb)
        return;

    if (context.in_renderpass)
        context.stop_render_pass();

    const auto device = state.device;
    if (!a1rgb5_pipeline) {
        const auto shader = vkutil::load_shader(device, state.static_assets / "shaders-builtin/vulkan/resolve_a1rgb5.comp.spv");
        if (!shader)
            throw std::runtime_error("Cannot load A1RGB5 resolve shader");
        const vk::DescriptorSetLayoutBinding binding{ 0, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute };
        vk::DescriptorSetLayoutCreateInfo descriptor_info{};
        descriptor_info.setBindings(binding);
        a1rgb5_set_layout = device.createDescriptorSetLayout(descriptor_info);
        vk::PipelineLayoutCreateInfo layout_info{};
        layout_info.setSetLayouts(a1rgb5_set_layout);
        a1rgb5_pipeline_layout = device.createPipelineLayout(layout_info);
        const vk::ComputePipelineCreateInfo pipeline_info{
            .stage = { .stage = vk::ShaderStageFlagBits::eCompute, .module = shader, .pName = "main" },
            .layout = a1rgb5_pipeline_layout
        };
        const auto result = device.createComputePipeline(nullptr, pipeline_info);
        device.destroy(shader);
        if (result.result != vk::Result::eSuccess)
            throw std::runtime_error("Cannot create A1RGB5 resolve pipeline");
        a1rgb5_pipeline = result.value;
    }

    if (!info.a1rgb5_set) {
        // Without maintenance2, an sRGB view would inherit storage usage. Keep
        // it off the surface and copy the encoded bytes through a UNORM image.
        if (!image.has_storage) {
            info.a1rgb5_copy = std::make_unique<vkutil::Image>(image.width, image.height, vk::Format::eR8G8B8A8Unorm);
            info.a1rgb5_copy->init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        }
        const vk::DescriptorPoolSize pool_size{ vk::DescriptorType::eStorageImage, 1 };
        vk::DescriptorPoolCreateInfo pool_info{ .maxSets = 1 };
        pool_info.setPoolSizes(pool_size);
        info.a1rgb5_pool = device.createDescriptorPool(pool_info);
        vk::DescriptorSetAllocateInfo allocation{ .descriptorPool = info.a1rgb5_pool };
        allocation.setSetLayouts(a1rgb5_set_layout);
        info.a1rgb5_set = device.allocateDescriptorSets(allocation)[0];
        const vk::DescriptorImageInfo image_info{ .imageView = info.a1rgb5_copy ? info.a1rgb5_copy->view : image.view, .imageLayout = vk::ImageLayout::eGeneral };
        vk::WriteDescriptorSet write{ .dstSet = info.a1rgb5_set, .dstBinding = 0, .descriptorType = vk::DescriptorType::eStorageImage };
        write.setImageInfo(image_info);
        device.updateDescriptorSets(write, {});
    }

    const auto cmd = context.render_cmd;
    auto *copy = info.a1rgb5_copy.get();
    const vk::ImageCopy region{
        .srcSubresource = vkutil::color_subresource_layer,
        .dstSubresource = vkutil::color_subresource_layer,
        .extent = { image.width, image.height, 1 }
    };
    const auto stage = copy ? vk::PipelineStageFlagBits::eTransfer : vk::PipelineStageFlagBits::eComputeShader;
    vk::ImageMemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = copy ? vk::AccessFlagBits::eTransferRead : vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image.image,
        .subresourceRange = vkutil::color_subresource_range
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, stage, {}, {}, {}, barrier);
    if (copy) {
        copy->transition_to_discard(cmd, vkutil::ImageLayout::TransferDst);
        cmd.copyImage(image.image, vk::ImageLayout::eGeneral, copy->image, vk::ImageLayout::eTransferDstOptimal, region);
        copy->transition_to(cmd, vkutil::ImageLayout::StorageImage);
    }

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, a1rgb5_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, a1rgb5_pipeline_layout, 0, info.a1rgb5_set, {});
    cmd.dispatch((image.width + 7) / 8, (image.height + 7) / 8, 1);

    if (copy) {
        copy->transition_to(cmd, vkutil::ImageLayout::TransferSrc);
        cmd.copyImage(copy->image, vk::ImageLayout::eTransferSrcOptimal, image.image, vk::ImageLayout::eGeneral, region);
    }
    barrier.srcAccessMask = copy ? vk::AccessFlagBits::eTransferWrite : vk::AccessFlagBits::eShaderWrite;
    barrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
    cmd.pipelineBarrier(stage, vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, barrier);

    // A mid-scene flush can leave copies of the pixels from before the resolve.
    info.mipmap_scene = 0;
    for (auto &casted : info.casted_textures) {
        if (casted.scene_timestamp > info.written_scene)
            casted.valid = false;
    }
}

// Copies the first columns and rows of an image that scenes drew to
static void copy_to_replacement(vk::CommandBuffer cmd_buffer, vk::Image old_image, vkutil::ImageLayout old_layout, vkutil::Image &image, uint32_t width, uint32_t height) {
    const vk::ImageCopy image_copy{
        .srcSubresource = vkutil::color_subresource_layer,
        .dstSubresource = vkutil::color_subresource_layer,
        .extent = { width, height, 1 }
    };
    // the draws before the copy wrote the surface as a color attachment, which the render pass does not make visible
    const vk::MemoryBarrier source_barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), source_barrier, {}, {});
    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
    cmd_buffer.copyImage(old_image, vkutil::get_underlying_layout(old_layout), image.image, vk::ImageLayout::eTransferDstOptimal, image_copy);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
}

bool VKSurfaceCache::add_storage_to_rendered_surface() {
    if (!rendered_surface || rendered_surface->texture.has_storage)
        return false;

    ColorSurfaceCacheInfo &info = *rendered_surface;
    vkutil::Image &old_image = info.texture;
    VKContext &context = *static_cast<VKContext *>(state.context);
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    // remember it for the next time this surface is created
    storage_surfaces.insert(info.surface.address);

    vkutil::Image image(old_image.width, old_image.height, old_image.format);
    init_color_surface_image(image, true, info.mip_levels);

    // The prerender buffer is submitted before the render buffer, and the copies of this surface it holds (for
    // the textures cast from it) now read the replacement: fill it with the surface as the scene found it
    copy_to_replacement(context.prerender_cmd, old_image.image, old_image.layout, image, old_image.width, old_image.height);
    if (info.mip_levels > 1) {
        vkutil::transition_image_layout_discard(context.prerender_cmd, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info.mip_levels - 1, 0, 1 });
        // the mip levels are made again from the next sample
        info.mipmap_scene = 0;
    }
    // then with what the draws of the scene so far made of it
    copy_to_replacement(context.render_cmd, old_image.image, old_image.layout, image, old_image.width, old_image.height);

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
    destroy_queue.add_image(old_image);
    old_image = std::move(image);
    return true;
}

SurfaceRetrieveResult VKSurfaceCache::retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color) {
    const SurfaceDesc surface = describe_color_surface(*color);
    vk::Format vk_format = color::translate_surface_format(surface.format,
        state.native_surface_formats, state.features.support_shader_interlock);

    const bool is_srgb = color->gamma != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    const bool resolve_in_place = support_image_view_usage && surface.base_format() == SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5
        && (vk_format == vk::Format::eR8G8B8A8Unorm || vk_format == vk::Format::eR8G8B8A8Srgb);
    const bool storage_view = resolve_in_place || state.features.support_shader_interlock;
    VKContext *context = reinterpret_cast<VKContext *>(state.context);

    bool same_format = false;
    // The closest surface that starts at or below this one and has some of its memory
    auto ite = color_address_lookup.upper_bound(surface.address);
    if (ite != color_address_lookup.begin() && (--ite)->second->surface.end() > surface.address) {
        ColorSurfaceCacheInfo &info = *ite->second;
        const SurfaceDesc &cached = info.surface;
        same_format = cached.base_format() == surface.base_format() && get_image_format(cached.format) == get_image_format(surface.format);
        // Below 1x two sizes in guest memory can have the same host size
        if (!same_format || !cached.has_places_of(surface)) {
            // The image doesn't have all the pixels of the surface, or has them in another format
            color_surface_queue.set_as_lru(&info);
        } else {
            color_surface_queue.set_as_mru(&info);

            // The draws of the scene and a load both use the component order of the scene
            info.surface.format = surface.format;
            // A smaller scene leaves the rest of the image as it is
            const SurfaceDesc whole = surface.widened(mem, cached.width, cached.height);
            if (state.surface_writes.begin_scene(state, mem, whole, false) && load_color_surface(mem, info, whole))
                state.surface_writes.mark_loaded(whole.address);

            last_written_surface = &info;
            rendered_surface = &info;
            info.written_scene = context->scene_timestamp;

            // if this surface has not been rendered to for the last 60 frames, consider it is not safe not to render all shaders to it
            constexpr uint64_t big_delay_between_frames = 60;
            state.pipeline_cache.can_use_deferred_compilation = state.frame_timestamp - info.last_frame_rendered < big_delay_between_frames;
            info.last_frame_rendered = state.frame_timestamp;

            if (storage_view && vk_format == vk::Format::eR8G8B8A8Srgb) {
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
    const SurfaceDesc old = info_added.surface;
    const vk::Image old_image = info_added.texture.image;
    const vkutil::ImageLayout old_layout = info_added.texture.layout;
    if (old_image) {
        // It may be the only copy of its last scene. One at the same address is stored already or gets overwritten.
        if (old.address != surface.address)
            store_skipped_surfaces(state, mem, old.address, old.address + 1);
        // deferred destruction of the existing surface
        destroy_surface(info_added);
        color_address_lookup.erase(old.address);
    }

    color_surface_queue.set_as_mru(&info_added);
    info_added.last_frame_rendered = state.frame_timestamp;

    color_address_lookup[surface.address] = &info_added;
    info_added.surface = surface;

    vkutil::Image &image = info_added.texture;
    image.width = static_cast<uint32_t>(surface.width * state.res_multiplier);
    image.height = static_cast<uint32_t>(surface.height * state.res_multiplier);
    image.format = storage_view && vk_format == vk::Format::eR8G8B8A8Srgb
        ? vk::Format::eR8G8B8A8Unorm
        : vk_format;
    image.layout = vkutil::ImageLayout::Undefined;

    info_added.mip_levels = get_surface_mip_levels(vk_format, image.width, image.height);
    info_added.written_scene = context->scene_timestamp;
    info_added.mipmap_scene = 0;
    init_color_surface_image(image, resolve_in_place || (state.features.support_shader_interlock && storage_surfaces.contains(surface.address)), info_added.mip_levels);

    // do it in the prerender if we read from this texture in the same scene (although this would be useless)
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;
    // must do a first transition to draw the placeholder color
    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);

    // Blending reads 1 as the alpha of a format without one, also when its image has an alpha
    const float clear_alpha = surface.base_format() == SCE_GXM_COLOR_BASE_FORMAT_U5U6U5 ? 1.0f : 0.0f;
    vk::ClearColorValue clear_color{ std::array<float, 4>({ 0.0f, 0.0f, 0.0f, clear_alpha }) };
    cmd_buffer.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_color, vkutil::color_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    if (info_added.mip_levels > 1)
        vkutil::transition_image_layout_discard(cmd_buffer, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info_added.mip_levels - 1, 0, 1 });
    // The first columns and rows can be at the same places in the image that it replaces
    const auto [columns, rows] = old.get_common_size(surface);
    const bool keeps_pixels = same_format && columns > 0;
    if (keeps_pixels)
        copy_to_replacement(cmd_buffer, old_image, old_layout, image, static_cast<uint32_t>(columns * state.res_multiplier), static_cast<uint32_t>(rows * state.res_multiplier));

    last_written_surface = &info_added;
    rendered_surface = &info_added;
    if (state.surface_writes.begin_scene(state, mem, surface, !keeps_pixels) && load_color_surface(mem, info_added, surface))
        state.surface_writes.mark_loaded(surface.address);

    // it's not impossible that this surface will be rendered once and only used after, so do not skip any shader on it
    state.pipeline_cache.can_use_deferred_compilation = false;

    if (storage_view && vk_format == vk::Format::eR8G8B8A8Srgb)
        return { retrieve_surface_gamma_view(state.device, info_added), &info_added.texture };
    return { info_added.texture.view, &info_added.texture };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_color_surface_as_texture(Address surface, const SceGxmTexture &gxm_texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only) {
    const auto ite = color_address_lookup.find(surface);
    if (ite == color_address_lookup.end())
        return std::nullopt;

    ColorSurfaceCacheInfo &info = *ite->second;
    const bool same_format = base_format == info.surface.base_format();
    vk::Format vk_format = color::translate_surface_format(same_format ? info.surface.format : static_cast<SceGxmColorFormat>(base_format),
        state.native_surface_formats, state.features.support_shader_interlock);

    const bool is_srgb = gxm_texture.gamma_mode != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    const SurfaceDesc texture = describe_texture(gxm_texture);
    const uint32_t bytes_per_pixel_requested = texture.bytes_per_pixel();
    const uint32_t bytes_per_pixel_in_store = info.surface.bytes_per_pixel();
    if (!same_format) {
        // the pixels of the images can't be copied to each other
        if (vk::blockSize(vk_format) != bytes_per_pixel_requested || vk::blockSize(info.texture.format) != bytes_per_pixel_in_store)
            return std::nullopt;
        // A copy would keep the component order of the image. With surface sync guest memory has the right one.
        if (!state.disable_surface_sync
            && (base_format == SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4 || !holds_guest_bits(info.surface.format, get_host_pixels(info))))
            return std::nullopt;
    }

    const auto start = info.surface.find_start(texture);
    if (!start)
        return std::nullopt;
    const uint32_t start_x = static_cast<uint32_t>(start->first * state.res_multiplier);
    const uint32_t start_sourced_line = static_cast<uint32_t>(start->second * state.res_multiplier);
    // In pixels of the texture
    const uint32_t image_width = info.texture.width * bytes_per_pixel_in_store / bytes_per_pixel_requested;
    const uint32_t image_height = info.texture.height;
    if (start_x >= image_width || start_sourced_line >= image_height)
        return std::nullopt;

    // Without the rows and columns that only the memory of some swizzled textures has
    const uint32_t original_width = gxm::get_width(gxm_texture);
    const uint32_t original_height = gxm::get_height(gxm_texture);
    const uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    const uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);
    if (start_sourced_line + height > image_height)
        LOG_WARN_ONCE("Trying to use texture partially in the surface cache");

    // We should be able to use this texture, so set it as mru
    color_surface_queue.set_as_mru(&info);

    const vk::ImageView color_handle_view = reinterpret_cast<VKContext *>(state.context)->current_color_view;
    const bool is_same_image = (color_handle_view == info.texture.view)
        || std::ranges::any_of(info.alternate_views, [&](const auto &alternate) { return alternate.view == color_handle_view; })
        || (info.gamma_view && color_handle_view == info.gamma_view);
    // Storage images use UNORM. Their sRGB sampling views must exclude storage usage.
    const bool sampled_only = (state.features.support_shader_interlock || info.texture.has_storage) && vk_format == vk::Format::eR8G8B8A8Srgb;

    const vk::ComponentMapping swizzle = texture::translate_swizzle(gxm::get_format(gxm_texture));
    const vk::ComponentMapping stored_swizzle = color::translate_swizzle(info.surface.format);
    // An image with more components than the format has ones that the texture must not show
    const bool other_components = swizzle != stored_swizzle || get_image_format(info.surface.format) != info.surface.base_format()
        || (swizzle.a == vk::ComponentSwizzle::eOne && vk::componentCount(info.texture.format) == 4);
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

    if (state.features.use_texture_viewport && same_format) {
        // use a texture viewport
        *texture_viewport = {
            .ratio = {
                original_width / static_cast<float>(info.surface.width),
                original_height / static_cast<float>(info.surface.height) },
            .offset = { start_x / static_cast<float>(image_width), start_sourced_line / static_cast<float>(image_height) }
        };

        // use the other view with the correct swizzle / gamma correction if anything differs
        const bool use_alternate = vk_format != info.texture.format || other_components;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(stored_swizzle, swizzle));
        result.format = info.texture.format;
        return result;
    }

    if (is_same_image || start_sourced_line != 0 || start_x != 0 || image_width != width || image_height != height || !same_format) {
        const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

        std::vector<CastedTexture> &casted_vec = info.casted_textures;

        // find the swizzle we need to apply
        const std::uint8_t components_in_store = vk::componentCount(info.texture.format);
        const std::uint8_t components_requested = vk::componentCount(vk_format);
        vk::ComponentMapping resulting_swizzle;
        // Only take into consideration the current swizzle when it makes sense
        // (Not perfect but better than doing this all the time)
        if (bytes_per_pixel_requested == bytes_per_pixel_in_store && components_in_store == components_requested)
            resulting_swizzle = vkutil::color_to_texture_swizzle(stored_swizzle, swizzle);
        else
            resulting_swizzle = swizzle;

        CastedTexture *casted = nullptr;

        // Look in cast cache and grab one. The cache really does not store immediate grab on now, but rather to reduce the synchronization in the pipeline (use different texture)
        for (size_t i = 0; i < casted_vec.size();) {
            if ((casted_vec[i].cropped_height == height) && (casted_vec[i].cropped_width == width) && (casted_vec[i].cropped_y == start_sourced_line) && (casted_vec[i].cropped_x == start_x) && (casted_vec[i].format == base_format) && (casted_vec[i].texture.format == vk_format) && (casted_vec[i].swizzle == resulting_swizzle)) {
                casted = &casted_vec[i];

                if (casted->scene_timestamp == scene_timestamp) {
                    // already copied for this scene, don't do it again
                    return TextureLookupResult{
                        (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
                        casted->texture.layout,
                        casted->texture.format,
                        (casted->mip_view != nullptr) && !base_level_only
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
        const int32_t copy_height = static_cast<int32_t>(std::min<uint32_t>(height, image_height - start_sourced_line));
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
                    (casted->mip_view != nullptr) && !base_level_only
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
                .swizzle = resulting_swizzle
            };
            casted->texture.width = width;
            casted->texture.height = height;
            casted->texture.format = vk_format;

            casted->mip_levels = get_surface_mip_levels(vk_format, casted->texture.width, casted->texture.height);
            casted->texture.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc, resulting_swizzle, vk::ImageCreateFlags(), nullptr, casted->mip_levels);
            casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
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
            casted->texture.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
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
        } else {
            LOG_INFO_ONCE("Game is doing typeless copies");
            // The rows go through a buffer, where the same bytes are pixels of both sizes
            const uint32_t row_bytes = align(static_cast<uint32_t>(info.surface.stride * state.res_multiplier) * bytes_per_pixel_in_store, bytes_per_pixel_requested);
            const vk::DeviceSize buffer_size = vk::DeviceSize{ row_bytes } * copy_height;
            if (!casted->transition_buffer.buffer || casted->transition_buffer.size < buffer_size) {
                // create or re-create the buffer
                state.frame().destroy_queue.add_buffer(casted->transition_buffer);
                casted->transition_buffer = vkutil::Buffer(buffer_size);
                casted->transition_buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc);
            }

            // copy the image to the buffer
            vk::BufferImageCopy copy_image_buffer{
                .bufferOffset = 0,
                .bufferRowLength = row_bytes / bytes_per_pixel_in_store,
                .bufferImageHeight = static_cast<uint32_t>(copy_height),
                .imageSubresource = vkutil::color_subresource_layer,
                .imageOffset = { 0,
                    static_cast<int32_t>(start_sourced_line),
                    0 },
                .imageExtent = { info.texture.width, static_cast<uint32_t>(copy_height), 1 }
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
            copy_image_buffer
                .setBufferOffset(start_x * bytes_per_pixel_requested)
                .setBufferRowLength(row_bytes / bytes_per_pixel_requested)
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
            (casted->mip_view != nullptr) && !base_level_only
        };
    } else {
        // the renderpass external dependencies should take care of the barrier
        const bool use_alternate = other_components || vk_format != info.texture.format;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(stored_swizzle, swizzle));
        if (use_alternate)
            result.layout = vkutil::ImageLayout::ColorAttachmentReadWrite;
        return result;
    }
}

void VKSurfaceCache::set_stencil_address(MemState &mem, DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data) {
    if (info.surface.stencil_data == stencil_data)
        return;

    // This image may have the only copy of the stencil at the old address, and another one of that at the new address
    release_samples(state, mem, info.surface.stencil_data.address(), SamplesKind::Stencil);
    release_samples(state, mem, stencil_data.address(), SamplesKind::Stencil);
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
            || cached_info->surface.get_stride() != depth_stencil->get_stride()
            || cached_info->surface.get_type() != depth_stencil->get_type();

        if (!need_remake) {
            if (!is_stencil_only) {
                // The same depth can come with stencil at another address
                set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);
            } else if (depth_stencil->force_load && !(state.surface_writes.can_load_stencil() && state.surface_writes.has_samples_in_memory(cached_info->surface.depth_data.address(), SamplesKind::Depth))) {
                store_skipped_samples(state, mem, cached_info->surface.depth_data.address());
            } else { // The scene can replace the depth of the image too
                release_samples(state, mem, cached_info->surface.depth_data.address(), SamplesKind::Depth);
            }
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
        release_samples(state, mem, cached_info->surface.depth_data.address(), SamplesKind::Depth);
        release_samples(state, mem, cached_info->surface.stencil_data.address(), SamplesKind::Stencil);
    }

    // erase it if it was used previously
    if (cached_info->surface.depth_data) {
        depth_address_lookup.erase(cached_info->surface.depth_data.address());
    }
    if (cached_info->texture.image)
        destroy_surface(*cached_info);

    // update the lookup info
    ds_surface_queue.set_as_mru(cached_info);
    if (depth_stencil->depth_data)
        depth_address_lookup[depth_stencil->depth_data.address()] = cached_info;
    set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);

    cached_info->surface = *depth_stencil;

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
        .depth = depth_stencil->background_depth,
        .stencil = depth_stencil->stencil
    };
    cmd_buffer.clearDepthStencilImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_value, vkutil::ds_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);

    return {
        image.view,
        &image
    };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_depth_stencil_as_texture(const TextureSource &source, const SceGxmTexture &texture, TextureViewport *texture_viewport) {
    const uint32_t memory_width = gxm::get_width(texture);
    const uint32_t memory_height = gxm::get_height(texture);
    const bool is_stencil = source.stencil != 0;
    const SamplesKind kind = is_stencil ? SamplesKind::Stencil : SamplesKind::Depth;
    const Address surface_address = is_stencil ? source.stencil : source.depth;
    const auto &surfaces = is_stencil ? stencil_address_lookup : depth_address_lookup;
    const auto it = surfaces.find(surface_address);
    if (it == surfaces.end())
        return std::nullopt;
    DepthStencilSurfaceCacheInfo &cached_info = *it->second;

    // The image has the size of an upscaled render target, rounded down, and memory has every sample of its pixels
    const SceGxmMultisampleMode multisample_mode = state.surface_writes.get_multisample_mode(surface_address, kind);
    const uint32_t samples_x = multisample_mode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1;
    const uint32_t samples_y = multisample_mode == SCE_GXM_MULTISAMPLE_NONE ? 1 : 2;
    const uint32_t surface_width = static_cast<uint32_t>(std::ceil(cached_info.texture.width / state.res_multiplier)) * samples_x;
    const uint32_t surface_height = static_cast<uint32_t>(std::ceil(cached_info.texture.height / state.res_multiplier)) * samples_y;
    const uint32_t width = std::max(static_cast<uint32_t>(memory_width * state.res_multiplier) / samples_x, 1U);
    const uint32_t height = std::max(static_cast<uint32_t>(memory_height * state.res_multiplier) / samples_y, 1U);

    // the image must have the start and all rows of the texture
    if (source.column >= surface_width || source.row + memory_height > surface_height)
        return std::nullopt;

    const vk::ImageAspectFlags aspect = is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
    vk::ComponentMapping mapping = texture::translate_swizzle(gxm::get_format(texture));
    // Not every GPU has the constant one for these images, but their alpha is always one
    for (vk::ComponentSwizzle *component : { &mapping.r, &mapping.g, &mapping.b, &mapping.a }) {
        if (*component == vk::ComponentSwizzle::eOne)
            *component = vk::ComponentSwizzle::eA;
    }

    // we sample from it, set the surface as most recently used
    ds_surface_queue.set_as_mru(&cached_info);

    vk::ImageView ds_attachment = reinterpret_cast<VKContext *>(state.context)->current_ds_view;
    const bool reading_ds_attachment = cached_info.texture.view == ds_attachment;
    const bool same_dimension = memory_width == surface_width
        && memory_height == surface_height
        && source.column == 0
        && source.row == 0;

    if (!reading_ds_attachment && (state.features.use_texture_viewport || same_dimension)) {
        // we can just sample from the surface itself

        const float inv_surface_width = 1 / static_cast<float>(surface_width);
        const float inv_surface_height = 1 / static_cast<float>(surface_height);
        if (state.features.use_texture_viewport) {
            texture_viewport->offset = {
                source.column * inv_surface_width,
                source.row * inv_surface_height
            };
            texture_viewport->ratio = {
                memory_width * inv_surface_width,
                memory_height * inv_surface_height
            };
        }

        return TextureLookupResult{
            retrieve_depth_stencil_view(cached_info.texture.image, cached_info.views, aspect, mapping),
            vkutil::ImageLayout::DepthStencilReadOnly,
            state.deep_stencil_use
        };
    }

    const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

    int read_surface_idx = -1;
    for (int i = 0; i < cached_info.read_surfaces.size(); i++) {
        auto &read_surface = cached_info.read_surfaces[i];
        if (read_surface.image.width == width
            && read_surface.image.height == height
            && read_surface.delta_row == source.row
            && read_surface.delta_col == source.column) {
            read_surface_idx = i;
            break;
        }
    }

    if (read_surface_idx == -1) {
        // no compatible read surface found

        DepthSurfaceView read_only{
            .image = vkutil::Image(width, height, state.deep_stencil_use),
            .scene_timestamp = 0,
            .delta_col = source.column,
            .delta_row = source.row,
        };
        read_only.image.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        // we want a texture view with only the depth or stencil aspect bit
        // TODO: not efficient
        state.device.destroy(read_only.image.view);
        read_only.image.view = nullptr;

        read_surface_idx = cached_info.read_surfaces.size();
        cached_info.read_surfaces.emplace_back(std::move(read_only));
    }

    DepthSurfaceView &read_only = cached_info.read_surfaces[read_surface_idx];
    const TextureLookupResult result{
        retrieve_depth_stencil_view(read_only.image.image, read_only.views, aspect, mapping),
        vkutil::ImageLayout::SampledImage,
        state.deep_stencil_use
    };

    // copy the depth stencil only once per scene
    if (read_only.scene_timestamp == scene_timestamp)
        return result;

    read_only.scene_timestamp = scene_timestamp;

    // use prerender cmd as we can't copy an image or use pipeline barriers in a render pass
    VKContext *context = reinterpret_cast<VKContext *>(state.context);
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;

    // The size of the image is rounded down, so its last samples can be past its end
    const uint32_t column = std::min(static_cast<uint32_t>(source.column * state.res_multiplier) / samples_x, cached_info.texture.width - 1);
    const uint32_t row = std::min(static_cast<uint32_t>(source.row * state.res_multiplier) / samples_y, cached_info.texture.height - 1);

    read_only.image.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);

    const uint32_t copy_width = std::min(width, cached_info.texture.width - column);
    const uint32_t copy_height = std::min(height, cached_info.texture.height - row);
    if (copy_width < width || copy_height < height) {
        // Without surface sync, the texture can go past the image
        cmd_buffer.clearDepthStencilImage(read_only.image.image, vk::ImageLayout::eTransferDstOptimal, vk::ClearDepthStencilValue{ 1.0f, 0 }, vkutil::ds_subresource_range);
        const vk::MemoryBarrier cleared{ .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eTransferWrite };
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, cleared, {}, {});
    }

    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
    vk::ImageSubresourceLayers layers = vkutil::color_subresource_layer;
    layers.aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
    vk::ImageCopy image_copy{
        .srcSubresource = layers,
        .srcOffset = { static_cast<int>(column), static_cast<int>(row), 0 },
        .dstSubresource = layers,
        .dstOffset = { 0, 0, 0 },
        .extent = { copy_width, copy_height, 1U }
    };
    cmd_buffer.copyImage(cached_info.texture.image, vk::ImageLayout::eTransferSrcOptimal, read_only.image.image, vk::ImageLayout::eTransferDstOptimal, image_copy);

    // transition back
    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    read_only.image.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage, vkutil::ds_subresource_range);

    return result;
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
        info.blit_image->width = info.surface.width;
        info.blit_image->height = info.surface.height;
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

    const uint32_t row_bytes = surface.width * host_bytes_per_pixel(surface.base_format(), pixels);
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

    // The textures cast from the image have the old pixels
    info.mipmap_scene = 0;
    destroy_casted_textures(info);
    return true;
}

void VKSurfaceCache::start_color_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store) {
    // prepare_color_store() found it
    ColorSurfaceCacheInfo &info = *color_address_lookup.find(store.surface.address)->second;

    vk::Image image_to_copy = info.texture.image;
    vk::ImageLayout image_layout = vk::ImageLayout::eGeneral;

    // The draws, through the attachment or as a storage image with shader interlock, are done before the blit or the copy reads the surface
    const vk::MemoryBarrier stored{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader, vk::PipelineStageFlagBits::eTransfer,
        {}, stored, {}, {});

    // The surface can be smaller than the image it is kept in
    const uint32_t width = std::min(store.surface.width, info.surface.width);
    const uint32_t height = std::min(store.surface.height, info.surface.height);

    if (state.res_multiplier != 1.0f) {
        // scale back the image using a blit command first
        vkutil::Image &blit_image = prepare_blit_image(cmd_buffer, info);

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

    const uint32_t pixel_bytes = host_bytes_per_pixel(store.surface.base_format(), store.pixels);

    const auto copy_to_buffer = [&](vk::Buffer buffer, uint32_t offset, uint32_t row_pixels) {
        const vk::BufferImageCopy copy{
            .bufferOffset = offset,
            .bufferRowLength = row_pixels,
            .bufferImageHeight = store.surface.height,
            .imageSubresource = vkutil::color_subresource_layer,
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { width, height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image_to_copy, image_layout, buffer, copy);
    };

    vk::Buffer mapping;
    uint32_t offset = 0;
    // The GPU must not write to the memory before the queued work that uses it. With the DoubleBuffer method, a queued transfer
    // may read an earlier store, whose pixels are still in the copy of the memory.
    const bool can_write_mapping = !state.completions.cpu_uses(store.surface.address, store.surface.end());
    if (is_stored_as_is(store.surface, store.pixels) && state.features.enable_memory_mapping && can_write_mapping)
        std::tie(mapping, offset) = state.get_matching_mapping(Ptr<void>(store.surface.address));

    // The GPU writes to the memory the guest mapped, or to its copy with the DoubleBuffer method
    if (mapping)
        copy_to_buffer(mapping, offset, store.surface.stride);

    // The CPU doesn't read the DoubleBuffer copy, which is usually uncached video memory: a 960x544 surface takes it 20 ms
    if (!mapping || state.mapping_method == MappingMethod::DoubleBuffer) {
        const uint32_t row_pixels = mapping ? store.surface.stride : store.surface.width;
        store.row_bytes = row_pixels * pixel_bytes;
        const size_t size = static_cast<size_t>(store.row_bytes) * store.surface.height;
        store.buffer = take_readback_buffer(size);
        copy_to_buffer(static_cast<const VKReadbackBuffer &>(*store.buffer).buffer.buffer, 0, row_pixels);
    }

    // The copy is done before anything uses the surface or the buffer again: the next draws, copies, reads of the memory as vertices or indices, and the CPU
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, copied, {}, {});
}

std::optional<SurfaceStore> VKSurfaceCache::prepare_color_store(const SurfaceDesc &surface) {
    const auto it = color_address_lookup.find(surface.address);
    if (it == color_address_lookup.end() || it->second->surface.base_format() != surface.base_format())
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

    return SurfaceStore{ .surface = surface, .tracking = state.surface_writes.get_samples_tracking(surface) };
}

vkutil::Image &VKSurfaceCache::prepare_samples_blit_image(vk::CommandBuffer cmd_buffer, DepthStencilSurfaceCacheInfo &info) {
    if (!info.blit_image) {
        // The size of the image was rounded down, this fits every surface it can be for
        info.blit_image = std::make_unique<vkutil::Image>(static_cast<uint32_t>(std::ceil((info.texture.width + 1) / state.res_multiplier)),
            static_cast<uint32_t>(std::ceil((info.texture.height + 1) / state.res_multiplier)), info.texture.format);
        info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
    }
    info.blit_image->transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    return *info.blit_image;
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
        vkutil::Image &blit_image = prepare_samples_blit_image(cmd_buffer, info);
        const vk::ImageSubresourceLayers layers{ vkutil::ds_subresource_range.aspectMask, 0, 0, 1 };
        const vk::ImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width * state.res_multiplier), static_cast<int32_t>(surface.height * state.res_multiplier), 1 } },
            .dstSubresource = layers,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width), static_cast<int32_t>(surface.height), 1 } },
        };
        cmd_buffer.blitImage(info.texture.image, vk::ImageLayout::eTransferSrcOptimal, blit_image.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
        image = &blit_image;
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

void VKSurfaceCache::load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) {
    // Both have the same size and are in the same image
    const SurfaceDesc &first = loaded[0] ? *loaded[0] : *loaded[1];
    const std::optional<SurfaceDesc> depth = describe_depth(surface, first.width, first.height);
    DepthStencilSurfaceCacheInfo *info = find_samples(depth ? *depth : *describe_stencil(surface, first.width, first.height));
    if (!info)
        return;

    const vk::CommandBuffer cmd_buffer = static_cast<VKContext *>(state.context)->prerender_cmd;
    // The scenes before are done with the image
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, drawn, {}, {});
    info->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    vk::ImageSubresourceLayers layers{ vkutil::ds_subresource_range.aspectMask, 0, 0, 1 };
    vk::ImageSubresourceRange missing = vkutil::ds_subresource_range;
    missing.aspectMask = {};
    if (!loaded[0]) {
        // Depth of other scenes that only the image has stays in it when the scene has none
        if (depth || state.surface_writes.has_samples_in_memory(info->surface.depth_data.address(), SamplesKind::Depth))
            missing.aspectMask |= vk::ImageAspectFlagBits::eDepth;
        else
            layers.aspectMask = vk::ImageAspectFlagBits::eStencil;
    }
    if (!loaded[1] && !loaded[0]->has_stencil())
        missing.aspectMask |= vk::ImageAspectFlagBits::eStencil;
    // A clear is always for the whole image, and the rest of the image of the surface stays as it is
    const bool scaled = state.res_multiplier != 1.0f;
    const bool temporary = scaled || missing.aspectMask;
    vkutil::Image &image = temporary ? prepare_samples_blit_image(cmd_buffer, *info) : info->texture;
    if (missing.aspectMask) {
        const vk::ClearDepthStencilValue background_value{ surface.background_depth, surface.stencil };
        cmd_buffer.clearDepthStencilImage(image.image, vk::ImageLayout::eTransferDstOptimal, background_value, missing);
    }

    for (const std::optional<SurfaceDesc> &samples : loaded) {
        if (!samples)
            continue;
        const uint32_t size = host_samples_size(*samples);
        TextureStagingBuffer &staging = state.texture_cache.take_staging_buffer(size);
        load_depth_stencil(*samples, Ptr<const uint8_t>(samples->address).get(mem), static_cast<uint8_t *>(staging.buffer.mapped_data) + staging.used_so_far);
        if (samples->has_depth()) {
            const vk::BufferImageCopy copy{
                .bufferOffset = staging.used_so_far,
                .bufferRowLength = samples->width,
                .imageSubresource = { vk::ImageAspectFlagBits::eDepth, 0, 0, 1 },
                .imageExtent = { first.width, first.height, 1 }
            };
            cmd_buffer.copyBufferToImage(staging.buffer.buffer, image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        }
        // Stencil in memory of its own is used instead of the one next to the depth
        if (samples->has_stencil() && !(samples->has_depth() && loaded[1])) {
            const vk::BufferImageCopy copy{
                .bufferOffset = staging.used_so_far + host_stencil_offset(*samples),
                .bufferRowLength = host_stencil_row_bytes(*samples),
                .imageSubresource = { vk::ImageAspectFlagBits::eStencil, 0, 0, 1 },
                .imageExtent = { first.width, first.height, 1 }
            };
            cmd_buffer.copyBufferToImage(staging.buffer.buffer, image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        }
        staging.used_so_far += size;
    }

    if (temporary)
        image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
    if (temporary && !scaled) {
        // Not every GPU can blit depth
        const vk::ImageCopy copy{
            .srcSubresource = layers,
            .dstSubresource = layers,
            .extent = { first.width, first.height, 1 }
        };
        cmd_buffer.copyImage(image.image, vk::ImageLayout::eTransferSrcOptimal, info->texture.image, vk::ImageLayout::eTransferDstOptimal, copy);
    } else if (scaled) {
        const vk::ImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(first.width), static_cast<int32_t>(first.height), 1 } },
            .dstSubresource = layers,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(first.width * state.res_multiplier), static_cast<int32_t>(first.height * state.res_multiplier), 1 } },
        };
        cmd_buffer.blitImage(image.image, vk::ImageLayout::eTransferSrcOptimal, info->texture.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
    }

    info->texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, copied, {}, {});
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
    if (info.surface.end() <= address.address())
        // they do not overlap
        return nullptr;

    if (info.surface.stride * info.surface.bytes_per_pixel() == pitch * 4) {
        // In assumption the format is RGBA8
        const size_t data_delta = address.address() - ite->first;
        uint32_t limited_height = viewport.height;
        if ((data_delta % (pitch * 4)) == 0) {
            uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / (pitch * 4)) * state.res_multiplier);
            if ((start_sourced_line + viewport.height) > info.texture.height) {
                // Sometimes the surface is just missing a little bit of lines
                if (start_sourced_line < info.texture.height) {
                    // Just limit the height and display it
                    limited_height = info.texture.height - start_sourced_line;
                } else {
                    LOG_ERROR("Trying to present non-existent segment in cached color surface!");
                    return nullptr;
                }
            }

            // Compute position in texture
            viewport.offset_x = 0;
            viewport.offset_y = start_sourced_line;
            viewport.width = std::min(viewport.width, info.texture.width);
            viewport.height = limited_height;
            viewport.texture_width = info.texture.width;
            viewport.texture_height = info.texture.height;

            const vk::ComponentMapping swizzle = color::translate_swizzle(info.surface.format);
            if (swizzle == vkutil::rgba_mapping && info.texture.format == vk::Format::eR8G8B8A8Unorm)
                return info.texture.view;

            // the right swizzle and without gamma correction
            return retrieve_alternate_view(info, vk::Format::eR8G8B8A8Unorm, vkutil::color_to_texture_swizzle(swizzle, vkutil::rgba_mapping), 1, false);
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
    if (info.surface.stride * info.surface.bytes_per_pixel() != pitch_byte || data_delta % pitch_byte != 0 || vk::blockSize(info.texture.format) != 4)
        return {};

    const uint32_t line_delta = static_cast<uint32_t>((data_delta / pitch_byte) * state.res_multiplier);
    if (line_delta >= info.texture.height)
        return {};

    const uint32_t real_height = std::min(height, info.texture.height - line_delta);
    // the frame can be wider than the surface, only copy what the surface has
    const uint32_t copy_width = std::min(width, info.texture.width);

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

} // namespace renderer::vulkan

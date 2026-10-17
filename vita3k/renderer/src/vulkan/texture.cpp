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

#include <renderer/vulkan/functions.h>

#include <renderer/vulkan/gxm_to_vulkan.h>

#include <vulkan/vulkan_format_traits.hpp>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <mem/state.h>
#include <renderer/functions.h>
#include <util/align.h>
#include <vkutil/vkutil.h>

#include <algorithm>
#include <mutex>
#include <string_view>

namespace renderer::vulkan {

// return if this format can be used to read a depth stencil buffer
// Only return the formats we support and make sense for now
// (technically we can read a D24S8 or D32 as R8R8R8R8, but it is not implemented
// yet and no game I am aware of does it)
static bool is_depth_stencil_compatible_format(SceGxmTextureBaseFormat format, bool &can_be_depth) {
    switch (format) {
        // D16 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        // D32 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
        // D32M format
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
        // D24S8 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
        can_be_depth = true;
        [[fallthrough]];
        // 8bit stencil
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        return true;
    default:
        return false;
    }
}

VKTextureCache::VKTextureCache(VKState &state)
    : state(state) {}

void VKTextureCache::cleanup() {
    for (auto &entry : textures) {
        state.device.destroy(entry.flat_view);
        entry.flat_view = nullptr;
        if (entry.texture.image)
            entry.texture.destroy();
        entry.cube_texture.destroy();
        entry.cube_valid = false;
    }

    for (auto &sampler : samplers)
        state.device.destroy(sampler);
    samplers.clear();
    linear_filter_support.clear();

    for (auto &staging : staging_buffers) {
        staging.buffer.destroy();
        staging.waiting_fence = nullptr;
        staging.scene_timestamp = ~0;
        staging.frame_timestamp = ~0;
    }

    staging_idx = 0;
    last_waited_scene = 0;
    current_texture = nullptr;
    gxm_texture = nullptr;
    cmd_buffer = nullptr;
    is_texture_transfer_ready = false;
    TextureCache::cleanup();
}

void sync_texture(VKContext &context, MemState &mem, std::size_t index, SceGxmTexture texture, const Config &config) {
    // why are we doing this here?
    // well textures are synced right before the draw
    // in particular, we know that the scissor is the correct one for the upcoming draw
    // and the texture copy needs to be in the correct prerender command for it to render fine
    // so start a new recording right now if the macroblock has changed
    context.check_for_macroblock_change(false);

    bool is_vertex = index >= SCE_GXM_MAX_TEXTURE_UNITS;

    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    if (gxm::is_paletted_format(base_format) && texture.palette_addr == 0) {
        if (!is_vertex)
            context.curr_frag_ublock.set_cast_sampler_bit(static_cast<int>(index), false, false);
        LOG_WARN("Ignoring null palette texture");
        return;
    }

    if (index >= SCE_GXM_MAX_TEXTURE_UNITS) {
        // Vertex textures
        context.shader_hints.vertex_textures[index - SCE_GXM_MAX_TEXTURE_UNITS] = format;
    } else {
        context.shader_hints.fragment_textures[index] = format;
    }

    std::optional<TextureLookupResult> lookup_result = std::nullopt;

    SceGxmColorBaseFormat format_target_of_texture;

    TextureViewport texture_viewport{};

    // linear strided textures use the mag filter as the min filter too
    const bool point_sampled = (texture.mag_filter == SCE_GXM_TEXTURE_FILTER_POINT)
        && ((texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) || (texture.min_filter == SCE_GXM_TEXTURE_FILTER_POINT));

    if (renderer::texture::convert_base_texture_format_to_base_color_format(base_format, format_target_of_texture)) {
        // try to retrieve it from the color surface cache
        lookup_result = context.state.surface_cache.retrieve_color_surface_as_texture(mem, texture, format_target_of_texture, &texture_viewport, point_sampled);
    }

    bool is_depth_surface = false;
    if (!lookup_result.has_value() && is_depth_stencil_compatible_format(base_format, is_depth_surface)) {
        // Try to retrieve depth/stencil cache
        lookup_result = context.state.surface_cache.retrieve_depth_stencil_as_texture(mem, texture, &texture_viewport);
    }

    if (mem.trace_webview_graphics.load(std::memory_order_relaxed)) {
        const uint64_t address = uint64_t(texture.data_addr) << 2;
        const uint64_t key = (address << 1) | static_cast<uint64_t>(lookup_result.has_value());
        if (context.traced_webview_textures.size() < 512 && context.traced_webview_textures.insert(key).second) {
            LOG_DEBUG("WebView graphics mem={} texture={} size={} dimensions={}x{} surface_cache={}",
                static_cast<void *>(&mem), log_hex(address), log_hex(gxm::texture_size(texture)),
                gxm::get_width(texture), gxm::get_height(texture), lookup_result.has_value());
        }
    }

    if (!is_vertex) {
        const uint32_t bit = 1U << index;
        if (lookup_result.has_value() && lookup_result->has_mipmaps)
            context.curr_frag_ublock.base_block.surface_mask |= bit;
        else
            context.curr_frag_ublock.base_block.surface_mask &= ~bit;
    }

    if (lookup_result.has_value()) {
        // get the sampler now
        const bool supports_linear = context.state.texture_cache.format_supports_linear_filter(lookup_result->format);
        const bool no_linear = !supports_linear || (is_depth_surface && !context.state.texture_cache.support_depth_linear_filtering);
        context.state.texture_cache.cache_and_bind_sampler(texture, no_linear, lookup_result->has_mipmaps);
    } else {
        if (!context.state.texture_cache.cache_and_bind_texture(texture, mem)) {
            auto &image_info = is_vertex
                ? context.vertex_textures[index - SCE_GXM_MAX_TEXTURE_UNITS]
                : context.fragment_textures[index];
            image_info = vk::DescriptorImageInfo{};
            if (is_vertex)
                context.last_vert_texture_count = ~0;
            else {
                context.last_frag_texture_count = ~0;
                context.curr_frag_ublock.set_cast_sampler_bit(static_cast<int>(index), false, false);
            }
            if (context.state.features.use_texture_viewport) {
                const TextureViewport default_viewport{};
                if (is_vertex) {
                    context.curr_vert_ublock.set_viewport_ratio(index - SCE_GXM_MAX_TEXTURE_UNITS, default_viewport.ratio);
                    context.curr_vert_ublock.set_viewport_offset(index - SCE_GXM_MAX_TEXTURE_UNITS, default_viewport.offset);
                } else {
                    context.curr_frag_ublock.set_viewport_ratio(index, default_viewport.ratio);
                    context.curr_frag_ublock.set_viewport_offset(index, default_viewport.offset);
                }
            }
            return;
        }
        auto &image = context.state.texture_cache.current_texture->texture;
        lookup_result = TextureLookupResult{
            image.view,
            image.layout,
            image.format
        };
    }

    const vk::ImageLayout layout = vkutil::get_underlying_layout(lookup_result->layout);
    context.bound_textures[index] = texture;
    if (!is_vertex)
        context.curr_frag_ublock.set_cast_sampler_bit(static_cast<int>(index), lookup_result->is_typeless_cast, lookup_result->cast_phase_hi);
    auto &cube_textures = is_vertex ? context.vertex_cube_textures : context.fragment_cube_textures;
    cube_textures.set(index % SCE_GXM_MAX_TEXTURE_UNITS,
        texture.texture_type() == SCE_GXM_TEXTURE_CUBE || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY);
    const vk::Sampler sampler = context.state.texture_cache.get_retrieved_sampler();

    vk::DescriptorImageInfo &image_info = is_vertex
        ? context.vertex_textures[index - SCE_GXM_MAX_TEXTURE_UNITS]
        : context.fragment_textures[index];
    if (image_info.sampler != sampler || image_info.imageView != lookup_result->view || image_info.imageLayout != layout) {
        image_info = vk::DescriptorImageInfo{
            .sampler = sampler,
            .imageView = lookup_result->view,
            .imageLayout = layout
        };
        // invalidate last descriptor set
        if (is_vertex)
            context.last_vert_texture_count = ~0;
        else
            context.last_frag_texture_count = ~0;
    }

    if (context.state.features.use_texture_viewport) {
        if (is_vertex) {
            context.curr_vert_ublock.set_viewport_ratio(index - SCE_GXM_MAX_TEXTURE_UNITS, texture_viewport.ratio);
            context.curr_vert_ublock.set_viewport_offset(index - SCE_GXM_MAX_TEXTURE_UNITS, texture_viewport.offset);
        } else {
            context.curr_frag_ublock.set_viewport_ratio(index, texture_viewport.ratio);
            context.curr_frag_ublock.set_viewport_offset(index, texture_viewport.offset);
        }
    }
}

void VKTextureCache::prepare_staging_buffer(bool is_configure) {
    assert(!is_texture_transfer_ready);
    VKContext *context = reinterpret_cast<VKContext *>(state.context);

    TextureStagingBuffer *staging_buffer = &staging_buffers[staging_idx];
    // some textures must be 16-bytes aligned, and staging_buffer->buffer.size is 16-bytes aligned
    staging_buffer->used_so_far = align(staging_buffer->used_so_far, 16);
    // we can keep using the same buffer as before if we are in the same scene and there is enough memory left
    bool use_previous_buffer = staging_buffer->buffer.buffer
        && (current_scene_timestamp == staging_buffer->scene_timestamp)
        && (staging_buffer->buffer.size - staging_buffer->used_so_far) >= current_texture->memory_needed;

    if (!use_previous_buffer) {
        staging_idx = (staging_idx + 1) % NB_TEXTURE_STAGING_BUFFERS;
        staging_buffer = &staging_buffers[staging_idx];
    }

    // if we are not using the previous buffer, we wait if the buffer was used at least once,
    // less than MAX_FRAMES_RENDERING frames ago and we have not yet waited for its fence
    const bool need_wait = !use_previous_buffer
        && is_frame_timestamp_in_flight(staging_buffer->frame_timestamp, state.frame_timestamp)
        && staging_buffer->scene_timestamp > last_waited_scene;
    const vk::Fence current_fence = context->next_fence;

    if (need_wait) {
        if (staging_buffer->scene_timestamp == current_scene_timestamp) {
            assert(current_fence == staging_buffer->waiting_fence);
            // special case, all the staging buffer are occupied by the current scene
            // submit the command buffer and wait for it
            context->prerender_cmd.end();
            context->cmdbuffers_to_submit.push_back(context->prerender_cmd);

            vk::SubmitInfo submit_info{};
            submit_info.setCommandBuffers(context->cmdbuffers_to_submit);
            try {
                std::lock_guard<std::mutex> lock(state.queue_mutex);
                state.general_queue.submit(submit_info, current_fence);
            } catch (const vk::DeviceLostError &) {
                state.report_device_lost("texture upload queue submit");
                throw;
            }
            context->cmdbuffers_to_submit.clear();

            auto result = state.wait_for_fences(current_fence, std::numeric_limits<uint64_t>::max());
            if (result != vk::Result::eSuccess) {
                LOG_ERROR("Could not wait for fences.");
                assert(false);
                return;
            }
            state.device.resetFences(current_fence);

            // also call begin again on the prerender command
            vk::CommandBufferBeginInfo begin_info{
                .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
            };
            context->prerender_cmd.begin(begin_info);

            // then set all buffers as unused
            for (auto &buffer : staging_buffers) {
                buffer.frame_timestamp = ~0;
                buffer.scene_timestamp = ~0;
            }
        } else {
            // wait for the fence, but don't reset it
            auto result = state.wait_for_fences(staging_buffer->waiting_fence, std::numeric_limits<uint64_t>::max());
            if (result != vk::Result::eSuccess) {
                LOG_ERROR("Could not wait for fences.");
                assert(false);
                return;
            }
            last_waited_scene = staging_buffer->scene_timestamp;
        }
    }

    // then we can use the buffer
    cmd_buffer = context->prerender_cmd;
    if (!use_previous_buffer) {
        staging_buffer->scene_timestamp = current_scene_timestamp;
        staging_buffer->frame_timestamp = state.frame_timestamp;
        staging_buffer->waiting_fence = current_fence;
        staging_buffer->used_so_far = 0;

        if (!staging_buffer->buffer.buffer || staging_buffer->buffer.size < current_texture->memory_needed) {
            // We need to create a buffer (or a bigger one). A destroyed staging buffer can
            // retain its previous size, so size alone does not tell us that it is usable.
            // There is no need to defer destruction here as it is no longer being used.
            staging_buffer->buffer.destroy();

            staging_buffer->buffer.size = current_texture->memory_needed;
            staging_buffer->buffer.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc);
        }
    }

    // now the transition
    vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = current_texture->mip_count,
        .baseArrayLayer = 0,
        .layerCount = current_texture->is_cube ? 6U : 1U
    };

    // if this is done during configure, layout is undefined, otherwise it is shader read only
    if (is_configure)
        vkutil::transition_image_layout(cmd_buffer, current_texture->texture.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::TransferDst, range);
    else
        vkutil::transition_image_layout_discard(cmd_buffer, current_texture->texture.image, vkutil::ImageLayout::SampledImage, vkutil::ImageLayout::TransferDst, range);

    is_texture_transfer_ready = true;
}

bool VKTextureCache::init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id) {
    // set a limit to the number of samplers which can be allocated at the same time
    const size_t max_sampler_used = std::min(state.physical_device_properties.limits.maxSamplerAllocationCount / 2, 512U);

    TextureCache::init(hashless_texture_cache, texture_folder, game_id, max_sampler_used);
    backend = Backend::Vulkan;

    samplers.resize(max_sampler_used);

    // check for linear filtering on depth support
    const vk::FormatProperties depth_linear = state.physical_device.getFormatProperties(state.deep_stencil_use);
    const vk::FormatProperties x8d24_support = state.physical_device.getFormatProperties(vk::Format::eX8D24UnormPack32);
    support_depth_linear_filtering = static_cast<bool>(depth_linear.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
    support_x8d24 = static_cast<bool>(x8d24_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);

    // other format
    const vk::FormatProperties e5rgb9_support = state.physical_device.getFormatProperties(vk::Format::eE5B9G9R9UfloatPack32);
    const vk::FormatProperties a2rgb10_support = state.physical_device.getFormatProperties(vk::Format::eA2R10G10B10UnormPack32);
    support_e5rgb9 = static_cast<bool>(e5rgb9_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);
    support_a2rgb10 = static_cast<bool>(a2rgb10_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);

    // TODO: PVRTC is mapped to RGBA8, so keep software decoding until native PVRTC formats are mapped.
    support_pvrt = false;

    // check for dxt support
    const vk::FormatProperties dxt_support = state.physical_device.getFormatProperties(vk::Format::eBc1RgbaSrgbBlock);
    // support_dxt might have already been set by the bcn patch on android
    support_dxt |= static_cast<bool>(dxt_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);

    // check for astc support
    const vk::FormatProperties astc_support = state.physical_device.getFormatProperties(vk::Format::eAstc4x4SrgbBlock);
    support_astc = static_cast<bool>(astc_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);

    // check for ETC2 support (ETC1 is a subset of ETC2)
    const vk::FormatProperties etc_support = state.physical_device.getFormatProperties(vk::Format::eEtc2R8G8B8UnormBlock);
    support_etc = static_cast<bool>(etc_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);

    return true;
}

void VKTextureCache::select(size_t index, const SceGxmTexture &texture) {
    current_texture = &textures[index];
    is_texture_transfer_ready = false;
}

static vk::Format linear_to_srgb(const vk::Format format) {
    switch (format) {
    case vk::Format::eR8Unorm:
        return vk::Format::eR8Srgb;
    case vk::Format::eR8G8Unorm:
        return vk::Format::eR8G8Srgb;
    case vk::Format::eR8G8B8A8Unorm:
        return vk::Format::eR8G8B8A8Srgb;
    case vk::Format::eBc1RgbaUnormBlock:
        return vk::Format::eBc1RgbaSrgbBlock;
    case vk::Format::eBc2UnormBlock:
        return vk::Format::eBc2SrgbBlock;
    case vk::Format::eBc3UnormBlock:
        return vk::Format::eBc3SrgbBlock;
    case vk::Format::eBc7UnormBlock:
        return vk::Format::eBc7SrgbBlock;
    case vk::Format::eEtc2R8G8B8UnormBlock:
        return vk::Format::eEtc2R8G8B8SrgbBlock;
    default: {
        LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(format));
        return format;
    }
    }
}

static vk::Format bcn_to_rgba8(const vk::Format format) {
    switch (format) {
    case vk::Format::eBc4UnormBlock:
        return vk::Format::eR8Unorm;
    case vk::Format::eBc4SnormBlock:
        return vk::Format::eR8Snorm;
    case vk::Format::eBc5UnormBlock:
        return vk::Format::eR8G8Unorm;
    case vk::Format::eBc5SnormBlock:
        return vk::Format::eR8G8Snorm;
    default:
        // BC1/2/3
        return vk::Format::eR8G8B8A8Unorm;
    }
}

// get an upper bound on the amount of memory needed to upload this texture
// the bound is only for one face and the base mip
static uint32_t get_image_memory_upper_bound(const SceGxmTexture &gxm_texture, const vk::Format vk_format, const SceGxmTextureBaseFormat base_format) {
    // we only want an upper bound, it doesn't matter if because of some conversions we later get the width instead of the stride
    // aligning to 8 takes care of the default stride values
    uint32_t stride = std::max(next_power_of_two(gxm::get_width(gxm_texture)), 8U);
    uint32_t height = std::max(next_power_of_two(gxm::get_height(gxm_texture)), 8U);

    if (gxm_texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        const uint32_t bpp = (gxm::bits_per_pixel(base_format) + 7) / 8;
        // the max is to handle the case of P4 textures
        stride = std::max<uint32_t>(stride, gxm::get_stride_in_bytes(gxm_texture) / bpp);
    }

    return ((stride * height) / vk::texelsPerBlock(vk_format)) * vk::blockSize(vk_format);
}

void VKTextureCache::configure_texture(const SceGxmTexture &gxm_texture) {
    const SceGxmTextureFormat format = gxm::get_format(gxm_texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);

    const vk::ComponentMapping swizzle = texture::translate_swizzle(format);

    const bool is_cube = (gxm_texture.texture_type() == SCE_GXM_TEXTURE_CUBE || gxm_texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY);

    uint32_t width = gxm::get_width(gxm_texture);
    uint32_t height = gxm::get_height(gxm_texture);

    const uint16_t mip_count = renderer::texture::get_upload_mip(gxm_texture.true_mip_count(), width, height);

    vk::Format vk_format = texture::translate_format(base_format);
    if (gxm::is_bcn_format(base_format) && !support_dxt)
        // texture will be decompressed
        vk_format = bcn_to_rgba8(vk_format);
    if (gxm::is_etc_format(base_format) && !support_etc)
        // texture will be decompressed
        vk_format = vk::Format::eR8G8B8A8Unorm;
    if (gxm_texture.gamma_mode)
        vk_format = linear_to_srgb(vk_format);

    state.frame().destroy_queue.add(current_texture->flat_view);
    if (current_texture->cube_texture.image)
        state.frame().destroy_queue.add_image(current_texture->cube_texture);
    current_texture->cube_texture = vkutil::Image();
    current_texture->cube_valid = false;
    current_texture->swizzle = swizzle;
    current_texture->mip_count = mip_count;
    current_texture->is_cube = is_cube;
    uint32_t memory_needed = get_image_memory_upper_bound(gxm_texture, vk_format, base_format);
    if (mip_count > 1)
        // using mips, the overall memory needed will be 4/3 of the base memory
        // round up to 3/2
        memory_needed += memory_needed / 2;
    if (mip_count > 1 && vk::texelsPerBlock(vk_format) > 1)
        // the smallest mips still take one whole block, which the estimate above does not cover for small textures
        memory_needed += 2 * vk::blockSize(vk_format);
    if (is_cube)
        memory_needed *= 6;
    current_texture->memory_needed = align(memory_needed, 16);
    vkutil::Image &image = current_texture->texture;

    // In case the cache is full, no need to put the previous image in the destroy queue
    // because of texture importation, we must be careful when destroying an image
    if (image.image)
        state.frame().destroy_queue.add_image(image);

    // manually initialize the image
    image.width = width;
    image.height = height;
    image.format = vk_format;

    // create image
    vk::ImageCreateInfo image_info{
        .flags = is_cube ? vk::ImageCreateFlagBits::eCubeCompatible : vk::ImageCreateFlags(),
        .imageType = vk::ImageType::e2D,
        .format = vk_format,
        .extent = vk::Extent3D{
            .width = width,
            .height = height,
            .depth = 1 },
        .mipLevels = mip_count,
        .arrayLayers = is_cube ? 6U : 1U,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    std::tie(image.image, image.allocation) = state.allocator.createImage(image_info, vkutil::vma_auto_alloc);

    // create image view
    vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = mip_count,
        .baseArrayLayer = 0,
        .layerCount = is_cube ? 6U : 1U
    };

    vk::ImageViewCreateInfo view_info{
        .image = image.image,
        .viewType = is_cube ? vk::ImageViewType::eCube : vk::ImageViewType::e2D,
        .format = vk_format,
        .components = swizzle,
        .subresourceRange = range
    };
    image.view = state.device.createImageView(view_info);

    if (!gxm_texture.normalize_mode)
        LOG_ERROR("Unhandled unnormalized texture, please report it to the developers");

    prepare_staging_buffer(true);
}

// add an alpha channel to u8u8u8 textures
static void *add_alpha_channel(const void *pixels, const uint32_t width, const uint32_t height, std::vector<uint8_t> &data) {
    data.resize(width * height * 4);

    const uint8_t *src = static_cast<const uint8_t *>(pixels);
    uint8_t *dst = data.data();
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            // set 1.0 as the alpha channel
            dst[3] = 255;

            src += 3;
            dst += 4;
        }
    }

    return data.data();
}

void VKTextureCache::upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height,
    uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) {
    if (!is_texture_transfer_ready)
        prepare_staging_buffer();

    vkutil::Image &image = current_texture->texture;
    TextureStagingBuffer &staging_buffer = staging_buffers[staging_idx];

    if (face > 0)
        face--;

    if (pixels_per_stride == 0)
        pixels_per_stride = width;

    const void *text_data = pixels;
    std::vector<uint8_t> temp_data;
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8) {
        text_data = add_alpha_channel(pixels, pixels_per_stride, height, temp_data);
        base_format = (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8) ? SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 : SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8;
    }

    vk::DeviceSize upload_size;
    uint32_t buffer_height = height;
    if (gxm::is_bcn_format(base_format) || (gxm::is_etc_format(base_format) && support_etc)) {
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        pixels_per_stride = align(pixels_per_stride, 4);
        buffer_height = align(buffer_height, 4);
    } else if (renderer::texture::is_astc_format(base_format)) {
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        const uint32_t block_height = gxm::get_block_size(base_format).second;
        // align can only be used with powers of 2 (not necessarily the case here)
        buffer_height = (buffer_height + block_height - 1) / block_height * block_height;
    } else {
        size_t bpp = gxm::bits_per_pixel(base_format);
        size_t bytes_per_pixel = (bpp + 7) >> 3;
        upload_size = pixels_per_stride * height * bytes_per_pixel;
    }

    if (staging_buffer.used_so_far + upload_size > staging_buffer.buffer.size) {
        LOG_ERROR("Staging buffer size left ({}) is too small for texture size {}!", staging_buffer.buffer.size - staging_buffer.used_so_far, upload_size);
        return;
    }

    memcpy(static_cast<uint8_t *>(staging_buffer.buffer.mapped_data) + staging_buffer.used_so_far, text_data, upload_size);

    vk::ImageSubresourceLayers layer{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = mip_index,
        .baseArrayLayer = static_cast<uint32_t>(face),
        .layerCount = 1
    };
    vk::BufferImageCopy region{
        .bufferOffset = staging_buffer.used_so_far,
        .bufferRowLength = pixels_per_stride,
        .bufferImageHeight = buffer_height,
        .imageSubresource = layer,
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1 }
    };
    cmd_buffer.copyBufferToImage(staging_buffer.buffer.buffer, image.image, vk::ImageLayout::eTransferDstOptimal, region);
    staging_buffer.used_so_far += upload_size;
}

void VKTextureCache::upload_done() {
    current_texture->cube_valid = false;
    // transition the texture back to read only
    vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = current_texture->mip_count,
        .baseArrayLayer = 0,
        .layerCount = current_texture->is_cube ? 6U : 1U
    };
    vkutil::transition_image_layout(cmd_buffer, current_texture->texture.image, vkutil::ImageLayout::TransferDst, vkutil::ImageLayout::SampledImage, range);
    current_texture->texture.layout = vkutil::ImageLayout::SampledImage;
    // this should not be necessary
    cmd_buffer = nullptr;
    is_texture_transfer_ready = false;
}

vk::ImageView VKTextureCache::retrieve_texture_view(VKContext &context, vk::ImageView view, bool is_cube) {
    const auto it = std::find_if(textures.begin(), textures.end(), [view](const TextureCacheEntry &entry) {
        return entry.texture.view == view;
    });
    if (it == textures.end() || !view) {
        LOG_ERROR_ONCE("Cannot create a compatible texture view outside the texture cache");
        return nullptr;
    }
    auto &entry = *it;
    if (entry.is_cube == is_cube)
        return view;
    if (!is_cube) {
        if (!entry.flat_view) {
            const vk::ImageViewCreateInfo view_info{
                .image = entry.texture.image,
                .viewType = vk::ImageViewType::e2D,
                .format = entry.texture.format,
                .components = entry.swizzle,
                .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, entry.mip_count, 0, 1 }
            };
            entry.flat_view = state.device.createImageView(view_info);
        }
        return entry.flat_view;
    }
    if (entry.cube_valid)
        return entry.cube_texture.view;

    const bool resize_faces = entry.texture.width != entry.texture.height;
    vk::Format cube_format = entry.texture.format;
    if (resize_faces) {
        // Compressed formats cannot be blit destinations; decode while resizing instead.
        if (vk::isCompressed(cube_format)) {
            const std::string_view numeric_format = vk::componentNumericFormat(cube_format, 0);
            cube_format = numeric_format == "SRGB" ? vk::Format::eR8G8B8A8Srgb
                                                   : (numeric_format == "UNORM" ? vk::Format::eR8G8B8A8Unorm : vk::Format::eR16G16B16A16Sfloat);
        }
        const auto source_features = state.physical_device.getFormatProperties(entry.texture.format).optimalTilingFeatures;
        const auto destination_features = state.physical_device.getFormatProperties(cube_format).optimalTilingFeatures;
        if (!(source_features & vk::FormatFeatureFlagBits::eBlitSrc) || !(destination_features & vk::FormatFeatureFlagBits::eBlitDst)) {
            LOG_ERROR_ONCE("Cannot resize a {} texture ({}x{}) into {} cube faces: blitting is unsupported",
                vk::to_string(entry.texture.format), entry.texture.width, entry.texture.height, vk::to_string(cube_format));
            return nullptr;
        }
    }

    auto &cube = entry.cube_texture;
    const vk::ImageSubresourceRange cube_range{ vk::ImageAspectFlagBits::eColor, 0, entry.mip_count, 0, 6 };
    if (!cube.image) {
        const uint32_t face_size = std::max(entry.texture.width, entry.texture.height);
        cube = vkutil::Image(face_size, face_size, cube_format);
        const vk::ImageCreateInfo image_info{
            .flags = vk::ImageCreateFlagBits::eCubeCompatible,
            .imageType = vk::ImageType::e2D,
            .format = cube.format,
            .extent = { cube.width, cube.height, 1 },
            .mipLevels = entry.mip_count,
            .arrayLayers = 6,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst
        };
        std::tie(cube.image, cube.allocation) = state.allocator.createImage(image_info, vkutil::vma_auto_alloc);
        const vk::ImageViewCreateInfo view_info{
            .image = cube.image,
            .viewType = vk::ImageViewType::eCube,
            .format = cube.format,
            .components = entry.swizzle,
            .subresourceRange = cube_range
        };
        cube.view = state.device.createImageView(view_info);
    }

    if (context.in_renderpass)
        context.stop_render_pass();
    const auto cmd = context.render_cmd;
    // SampledImage's shared barriers cover fragment/compute sampling, not vertex sampling.
    const vk::MemoryBarrier vertex_reads{
        .srcAccessMask = vk::AccessFlagBits::eShaderRead,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eVertexShader, vk::PipelineStageFlagBits::eTransfer, {}, vertex_reads, {}, {});
    const vk::ImageSubresourceRange source_range{ vk::ImageAspectFlagBits::eColor, 0, entry.mip_count, 0, 1 };
    entry.texture.transition_to(cmd, vkutil::ImageLayout::TransferSrc, source_range);
    cube.transition_to_discard(cmd, vkutil::ImageLayout::TransferDst, cube_range);
    // A 2D binding has only one face: preserve it without reading five nonexistent guest faces.
    for (uint32_t mip = 0; mip < entry.mip_count; ++mip) {
        for (uint32_t face = 0; face < 6; ++face) {
            if (resize_faces) {
                const vk::ImageBlit blit{
                    .srcSubresource = { vk::ImageAspectFlagBits::eColor, mip, 0, 1 },
                    .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{}, vk::Offset3D{ static_cast<int32_t>(std::max(1U, entry.texture.width >> mip)), static_cast<int32_t>(std::max(1U, entry.texture.height >> mip)), 1 } },
                    .dstSubresource = { vk::ImageAspectFlagBits::eColor, mip, face, 1 },
                    .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{}, vk::Offset3D{ static_cast<int32_t>(std::max(1U, cube.width >> mip)), static_cast<int32_t>(std::max(1U, cube.height >> mip)), 1 } }
                };
                cmd.blitImage(entry.texture.image, vk::ImageLayout::eTransferSrcOptimal, cube.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
            } else {
                const vk::ImageCopy copy{
                    .srcSubresource = { vk::ImageAspectFlagBits::eColor, mip, 0, 1 },
                    .dstSubresource = { vk::ImageAspectFlagBits::eColor, mip, face, 1 },
                    .extent = { std::max(1U, cube.width >> mip), std::max(1U, cube.height >> mip), 1 }
                };
                cmd.copyImage(entry.texture.image, vk::ImageLayout::eTransferSrcOptimal, cube.image, vk::ImageLayout::eTransferDstOptimal, copy);
            }
        }
    }
    entry.texture.transition_to(cmd, vkutil::ImageLayout::SampledImage, source_range);
    cube.transition_to(cmd, vkutil::ImageLayout::SampledImage, cube_range);
    const vk::MemoryBarrier vertex_samples{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eShaderRead
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexShader, {}, vertex_samples, {}, {});
    entry.cube_valid = true;
    return cube.view;
}

bool VKTextureCache::format_supports_linear_filter(vk::Format format) {
    const auto [it, inserted] = linear_filter_support.try_emplace(format, false);
    if (inserted)
        it->second = static_cast<bool>(state.physical_device.getFormatProperties(format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
    return it->second;
}

void VKTextureCache::configure_sampler(size_t index, const SceGxmTexture &texture, bool no_linear, bool has_mipmaps) {
    vk::Sampler &sampler = samplers[index];
    if (sampler) {
        // the previous one has not been used for a while, we can destroy it
        state.device.destroy(sampler);
    }

    // linear strided textures use the mag filter as the min filter too
    const bool is_linear_strided = texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED;

    const SceGxmTextureAddrMode uaddr = static_cast<SceGxmTextureAddrMode>(texture.uaddr_mode);
    const SceGxmTextureAddrMode vaddr = static_cast<SceGxmTextureAddrMode>(texture.vaddr_mode);
    // Note: I don't know what to do with the MIPMAP version of SceGxmTextureFilter
    SceGxmTextureFilter mag_filter = static_cast<SceGxmTextureFilter>(texture.mag_filter);
    SceGxmTextureFilter min_filter = is_linear_strided ? mag_filter : static_cast<SceGxmTextureFilter>(texture.min_filter);

    if (no_linear) {
        min_filter = SCE_GXM_TEXTURE_FILTER_POINT;
        mag_filter = SCE_GXM_TEXTURE_FILTER_POINT;
    }

    // create sampler
    vk::SamplerCreateInfo sampler_info{
        .magFilter = texture::translate_filter(mag_filter),
        .minFilter = texture::translate_filter(min_filter),
        .mipmapMode = texture.mip_filter && !no_linear ? vk::SamplerMipmapMode::eLinear : vk::SamplerMipmapMode::eNearest,
        .addressModeU = texture::translate_address_mode(uaddr),
        .addressModeV = texture::translate_address_mode(vaddr),
        .addressModeW = vk::SamplerAddressMode::eRepeat,
        .mipLodBias = (static_cast<float>(texture.lod_bias) - 31.f) / 8.f,
        .maxAnisotropy = static_cast<float>(anisotropic_filtering),
        .compareEnable = VK_FALSE,
        .minLod = static_cast<float>(texture.true_lod_min()),
        .maxLod = VK_LOD_CLAMP_NONE,
        .unnormalizedCoordinates = VK_FALSE,
    };

    // textures that are point-sampled or have no mipmaps (lookup tables...) can contain data other than color
    sampler_info.anisotropyEnable = (anisotropic_filtering > 1) && (sampler_info.magFilter != vk::Filter::eNearest || sampler_info.minFilter != vk::Filter::eNearest)
        && has_mipmaps;

    sampler = state.device.createSampler(sampler_info);
}

void VKTextureCache::import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) {
    uint32_t texture_size;
    if (renderer::texture::is_astc_format(base_format)) {
        texture_size = renderer::texture::get_compressed_size(base_format, width, height);
    } else {
        const size_t bpp = gxm::bits_per_pixel(base_format);
        texture_size = static_cast<uint32_t>((align(width, 4) * align(height, 4) * bpp) / 8);
    }
    current_texture->memory_needed = align(texture_size, 16);

    current_texture->mip_count = mipcount;
    if (mipcount > 1)
        current_texture->memory_needed += current_texture->memory_needed / 2;

    const bool is_cube = current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE || current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    current_texture->is_cube = is_cube;
    if (is_cube)
        current_texture->memory_needed *= 6;

    vkutil::Image &image = current_texture->texture;
    // In case the cache is full, no need to put the previous image in the destroy queue
    // because of texture importation, we must be careful when destroying an image
    state.frame().destroy_queue.add(current_texture->flat_view);
    if (image.image)
        state.frame().destroy_queue.add_image(image);

    if (current_texture->cube_texture.image)
        state.frame().destroy_queue.add_image(current_texture->cube_texture);
    current_texture->cube_texture = vkutil::Image();
    current_texture->cube_valid = false;

    vk::Format vk_format = texture::translate_format(base_format);
    if (is_srgb)
        vk_format = linear_to_srgb(vk_format);

    // manually initialize the image
    image.width = width;
    image.height = height;
    image.format = vk_format;

    // create image
    vk::ImageCreateInfo image_info{
        .flags = is_cube ? vk::ImageCreateFlagBits::eCubeCompatible : vk::ImageCreateFlags(),
        .imageType = vk::ImageType::e2D,
        .format = vk_format,
        .extent = vk::Extent3D{
            .width = width,
            .height = height,
            .depth = 1 },
        .mipLevels = mipcount,
        .arrayLayers = is_cube ? 6U : 1U,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    std::tie(image.image, image.allocation) = state.allocator.createImage(image_info, vkutil::vma_auto_alloc);

    // create image view
    vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = mipcount,
        .baseArrayLayer = 0,
        .layerCount = is_cube ? 6U : 1U
    };

    vk::ComponentMapping swizzle{ vk::ComponentSwizzle::eR, vk::ComponentSwizzle::eG, vk::ComponentSwizzle::eB, vk::ComponentSwizzle::eA };
    if (nb_components == 3) {
        swizzle.a = vk::ComponentSwizzle::eOne;
    } else if (nb_components <= 2) {
        // use the real swizzle
        swizzle = texture::translate_swizzle(gxm::get_format(current_info->texture));
    }

    // u5u6u5 is stored as bgr in vulkan
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5) {
        swap_rb = !swap_rb;
    }

    // this format is stored as abgr in vulkan
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4) {
        std::swap(swizzle.r, swizzle.a);
        std::swap(swizzle.g, swizzle.b);
    }

    if (swap_rb)
        std::swap(swizzle.r, swizzle.b);

    current_texture->swizzle = swizzle;
    vk::ImageViewCreateInfo view_info{
        .image = image.image,
        .viewType = is_cube ? vk::ImageViewType::eCube : vk::ImageViewType::e2D,
        .format = vk_format,
        .components = swizzle,
        .subresourceRange = range
    };
    image.view = state.device.createImageView(view_info);

    prepare_staging_buffer(true);
}

} // namespace renderer::vulkan

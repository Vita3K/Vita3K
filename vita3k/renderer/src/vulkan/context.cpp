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

#include <renderer/vulkan/types.h>

#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#include <renderer/vulkan/state.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <renderer/color_store.h>
#include <renderer/functions.h>

#include <util/log.h>

#include <algorithm>
#include <numeric>

#ifdef __ANDROID__
#include <util/android_driver.h>
#endif

namespace renderer::vulkan {

static constexpr uint32_t QUERIES_PER_POOL = 256;

#ifdef __ANDROID__
bool VKState::support_custom_drivers() {
    return android_driver::support_custom_drivers();
}
#endif

void VKState::end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) {
    VKContext &context = static_cast<VKContext &>(scene_context);
    if (!context.is_recording)
        return;

    std::optional<SurfaceStore> color_store;
    if (store)
        color_store = surface_cache.prepare_color_store(mem, surface);
    context.stop_recording(true, color_store ? &*color_store : nullptr);
    if (color_store) {
        color_store->mem = &mem;
        color_store->watch_reads = watch_reads;
        completions.push(std::move(*color_store));
    }
}

bool VKState::can_store_samples(bool depth) const {
    // Another format would round the depth before the store does, and D16 has no stencil
    const bool has_samples = depth ? deep_stencil_use == vk::Format::eD32SfloatS8Uint : deep_stencil_use != vk::Format::eD16Unorm;
    return has_samples && (res_multiplier == 1.0f || can_scale_depth);
}

void VKState::load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) {
    surface_cache.load_samples(mem, loaded, surface);
}

void VKState::store_surface(MemState &mem, const SurfaceDesc &surface) {
    std::optional<SurfaceStore> store = surface.samples ? surface_cache.prepare_samples_store(mem, surface) : surface_cache.prepare_color_store(mem, surface);
    if (!store)
        return;
    store->mem = &mem;
    store->watch_reads = disable_surface_sync;

    // the scenes that drew to it are submitted, so a command buffer of its own comes after them
    FrameObject &current = frame();
    const vk::CommandBuffer cmd_buffer = vkutil::create_single_time_command(device, current.render_pool);
    if (surface.samples)
        surface_cache.start_samples_store(cmd_buffer, *store);
    else
        surface_cache.start_color_store(cmd_buffer, *store);
    cmd_buffer.end();

    vk::Fence fence = device.createFence({});
    vk::SubmitInfo submit_info{};
    submit_info.setCommandBuffers(cmd_buffer);
    {
        const std::lock_guard<std::mutex> lock(queue_mutex);
        general_queue.submit(submit_info, fence);
    }
    completions.push(GpuWait{ reinterpret_cast<uint64_t>(static_cast<VkFence>(fence)) });
    completions.push(std::move(*store));

    // new_frame() waits for the fence before it destroys both
    current.rendered_fences.push_back(fence);
    current.destroy_queue.add(fence);
    current.destroy_queue.add_cmd_buffer(cmd_buffer, current.render_pool);
}

uint32_t VKState::get_free_query() {
    const std::lock_guard<std::mutex> lock(query_mutex);
    if (free_queries.empty()) {
        const uint32_t first = static_cast<uint32_t>(query_pools.size()) * QUERIES_PER_POOL + 1;
        query_pools.push_back(device.createQueryPool({ .queryType = vk::QueryType::eOcclusion, .queryCount = QUERIES_PER_POOL }));
        free_queries.resize(QUERIES_PER_POOL);
        std::iota(free_queries.begin(), free_queries.end(), first);
    }
    const uint32_t query = free_queries.back();
    free_queries.pop_back();
    return query;
}

std::pair<vk::QueryPool, uint32_t> VKState::find_query(uint32_t query) {
    const std::lock_guard<std::mutex> lock(query_mutex);
    return { query_pools[(query - 1) / QUERIES_PER_POOL], (query - 1) % QUERIES_PER_POOL };
}

uint32_t VKState::take_query_result(uint32_t query) {
    const auto [pool, slot] = find_query(query);
    uint32_t samples = 0;
    if (device.getQueryPoolResults(pool, slot, 1, sizeof(samples), &samples, sizeof(samples), vk::QueryResultFlagBits::eWait) != vk::Result::eSuccess)
        LOG_ERROR("Could not get the result of a visibility query");
    const std::lock_guard<std::mutex> lock(query_mutex);
    free_queries.push_back(query);
    return samples;
}

bool VKState::wait_fence(uint64_t fence, bool wait) {
    // the fence is not reset here, it can still be waited for until new_frame() resets it
    const vk::Fence vk_fence(reinterpret_cast<VkFence>(fence));
    // the wait ends from time to time so that the thread sees a shutdown
    const auto result = wait_for_fences(vk_fence, wait ? 100'000'000ULL : 0);
    if (result == vk::Result::eTimeout)
        return false;
    if (result != vk::Result::eSuccess) {
        LOG_ERROR("Could not wait for fences.");
        assert(false);
    }
    return true;
}

void set_context(VKContext &context, MemState &mem, VKRenderTarget *rt, const FeatureState &features) {
    context.state.surface_cache.resolve_ds_scene_end(mem, context.scene_wrote_depth);
    context.scene_wrote_depth = false;
    context.scene_has_drawn = false;
    context.scene_macroblock_flushed = false;
    context.render_target = rt;

    SceGxmColorSurface *color_surface_fin = &context.record.color_surface;
    // set these values for the pipeline cache
    context.record.color_base_format = get_image_format(color_surface_fin->colorFormat);
    context.record.is_gamma_corrected = static_cast<bool>(color_surface_fin->gamma);
    vk::Format vk_format = color::translate_surface_format(color_surface_fin->colorFormat,
        context.state.native_surface_formats, features.support_shader_interlock);

    if (color_surface_fin->gamma && vk_format == vk::Format::eR8G8B8A8Unorm) {
        vk_format = vk::Format::eR8G8B8A8Srgb;
    }

    if (color_surface_fin->data.address() == 0) {
        color_surface_fin = nullptr;

        // set back default values
        vk_format = vk::Format::eR8G8B8A8Unorm;
        context.record.color_surface.downscale = static_cast<bool>(rt->multisample_mode);
        context.record.is_gamma_corrected = false;
        context.record.is_maskupdate = false;
        context.record.color_base_format = SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8;
    }
    context.current_color_format = vk_format;

    SceGxmDepthStencilSurface *ds_surface_fin = &context.record.depth_stencil_surface;
    // Only memoryless depth/stencil surfaces use the transient attachment.
    if (!ds_surface_fin->depth_data && !ds_surface_fin->stencil_data) {
        ds_surface_fin = nullptr;
    }

    VKState &state = context.state;
    context.scene_color_surface = color_surface_fin;
    context.scene_ds_surface = ds_surface_fin;
    context.start_recording();

    if (!color_surface_fin)
        rt->ensure_color(context.render_cmd);

    if (features.use_mask_bit) {
        // the mask is only cleared if the scene uses it
        rt->mask_initial_value = context.record.depth_stencil_surface.mask ? 1.0f : 0.0f;
        rt->mask_clear_pending = true;
        rt->mask_may_reject = rt->mask_initial_value == 0.0f;
    }

    bool force_load = context.record.depth_stencil_surface.force_load;
    bool force_store = context.record.depth_stencil_surface.force_store;
    if (ds_surface_fin == nullptr) {
        // no memory backing the depth stencil
        force_load = false;
        force_store = false;
    }
    if (context.state.features.support_shader_interlock || features.use_mask_bit || rt->has_macroblock_sync)
        // Preserve depth/stencil when a mask update or macroblock sync splits the scene.
        force_store = true;
    bool depth_load = force_load;
    if (ds_surface_fin) {
        const bool game_stores = context.record.depth_stencil_surface.force_store;
        const bool depth_content_valid = state.surface_cache.begin_ds_scene_depth_check(mem, *ds_surface_fin, game_stores, context.record.color_surface.data.address());
        const bool can_load_memory = rt->multisample_mode == SCE_GXM_MULTISAMPLE_NONE
            && !state.disable_surface_sync && state.can_store_samples(true);
        if (game_stores && !depth_content_valid && !can_load_memory)
            depth_load = false;
    }
    context.initial_depth_load = depth_load;
    context.current_render_pass = context.state.pipeline_cache.retrieve_render_pass(vk_format, depth_load, force_load, force_store, color_surface_fin == nullptr, false,
        context.record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16, &context.current_render_pass_has_raw_attachment);
    context.initial_render_pass = context.current_render_pass;
    context.initial_render_pass_has_raw_attachment = context.current_render_pass_has_raw_attachment;
    context.initial_depth_stencil_clear = depth_load ? vk::ImageAspectFlags() : vk::ImageAspectFlagBits::eDepth;
    if (!force_load)
        context.initial_depth_stencil_clear |= vk::ImageAspectFlagBits::eStencil;
    if (context.state.features.support_shader_interlock)
        // also retrieve / create the shader interlock pass
        context.current_shader_interlock_pass = context.state.pipeline_cache.retrieve_render_pass(vk_format, true, true, true, color_surface_fin == nullptr, true);

    Framebuffer &framebuffer = state.surface_cache.retrieve_framebuffer_handle(mem, rt, color_surface_fin, ds_surface_fin, context.current_render_pass, context.current_shader_interlock_pass, context.current_color_view, context.current_ds_view);
    context.current_framebuffer = framebuffer.standard;
    context.current_framebuffer_extent = framebuffer.extent;
    context.current_shader_interlock_framebuffer = framebuffer.shader_interlock;
    context.current_framebuffer_extent = framebuffer.extent;
    context.current_color_base_image = framebuffer.base_image;
    context.current_color_surface = framebuffer.color_surface;
    context.current_color_storage_view = framebuffer.storage_color_view ? framebuffer.storage_color_view : framebuffer.base_image->view;

    // make sure we are not keeping any texture from the previous pass
    // (textures can be still bound even though they are not used)
    context.last_vert_texture_count = ~0;
    context.last_frag_texture_count = ~0;
    for (int i = 0; i < 16; i++) {
        context.vertex_textures[i].sampler = nullptr;
        context.fragment_textures[i].sampler = nullptr;
    }

    context.is_first_scene_draw = true;
    context.initialized_macroblocks = 0;
    context.rendered_area.reset();
    context.last_macroblock_x = ~0;
    context.last_macroblock_y = ~0;
    context.ignore_macroblock = false;
}

void VKContext::start_recording() {
    if (is_recording) {
        LOG_ERROR("Attempt to start recording while already recording");
        return;
    }

    if (render_target == nullptr) {
        LOG_ERROR("Recording started without a set command buffer");
        return;
    }

    scene_timestamp++;

    if (render_target->last_used_frame != state.frame_timestamp) {
        // reset idx if we are in a new frame
        render_target->cmd_buffer_idx = 0;
        render_target->last_used_frame = state.frame_timestamp;
    }

    // safety check
    if (render_target->cmd_buffer_idx == render_target->cmd_buffers[state.current_frame_idx].size()) {
        LOG_WARN_ONCE("Render Target is using more scenes per frame than what was planned!");

        // add additional cmd buffers, fences and semaphores
        vk::CommandBufferAllocateInfo cmd_buffer_info{
            .commandPool = state.frame().render_pool,
            .commandBufferCount = 1
        };
        render_target->cmd_buffers[state.current_frame_idx].push_back(state.device.allocateCommandBuffers(cmd_buffer_info)[0]);

        cmd_buffer_info.commandPool = state.frame().prerender_pool;
        render_target->pre_cmd_buffers[state.current_frame_idx].push_back(state.device.allocateCommandBuffers(cmd_buffer_info)[0]);

        // the new fence is the next one to use, the ones after it can still belong to earlier frames
        vk::FenceCreateInfo fence_info{};
        render_target->fences.insert(render_target->fences.begin() + render_target->fence_idx, state.device.createFence(fence_info));
    }

    if (next_fence == nullptr) {
        next_fence = render_target->fences[render_target->fence_idx];
        // only increase the fence index if we used the previous one
        render_target->fence_idx = (render_target->fence_idx + 1) % render_target->fences.size();
        // the texture uploads from now on wait for this fence
        state.texture_cache.current_scene_timestamp = scene_timestamp;
    }

    render_cmd = render_target->cmd_buffers[state.current_frame_idx][render_target->cmd_buffer_idx];
    prerender_cmd = render_target->pre_cmd_buffers[state.current_frame_idx][render_target->cmd_buffer_idx];
    render_target->cmd_buffer_idx++;

    vk::CommandBufferBeginInfo begin_info{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
    };
    render_cmd.begin(begin_info);
    prerender_cmd.begin(begin_info);

    is_recording = true;
    has_recorded_render_pass = false;
    scene_has_drawn = false;

    // set all the dynamic state here
    render_cmd.setViewport(0, viewport);
    viewport_growth = 1.0f;
    render_cmd.setScissor(0, scissor);
    scissor_set = scissor;
    sync_depth_bias(*this);
    sync_point_line_width(*this, true);
    sync_stencil_func(*this, false);
    if (record.two_sided == SCE_GXM_TWO_SIDED_ENABLED) {
        sync_stencil_func(*this, true);
    }
}

// we only need one descriptor per scene, so this does not need to be too big
static constexpr uint32_t DESCRIPTOR_PACK_SIZE = 16;

static vk::DescriptorSet retrieve_color_descriptor(VKState &state, FrameDescriptor &frame_descriptor) {
    if (frame_descriptor.descriptors_idx < frame_descriptor.sets.size())
        return frame_descriptor.sets[frame_descriptor.descriptors_idx++];

    // we have no more frame descriptor available, create a bunch of new one for this specific layout
    const uint32_t storage_count = uint32_t{ state.features.support_shader_interlock } + uint32_t{ state.features.use_mask_bit } + uint32_t{ state.features.preserve_f16_nan_as_u16 };
    const uint32_t input_count = uint32_t{ !state.features.support_shader_interlock }
        + uint32_t{ state.features.use_mask_bit && state.features.support_shader_interlock } + uint32_t{ state.features.preserve_f16_nan_as_u16 };
    std::vector<vk::DescriptorPoolSize> pool_sizes;
    if (storage_count)
        pool_sizes.push_back({ vk::DescriptorType::eStorageImage, storage_count * DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING });
    if (input_count)
        pool_sizes.push_back({ vk::DescriptorType::eInputAttachment, input_count * DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING });

    vk::DescriptorPoolCreateInfo descriptor_pool_info{
        .maxSets = DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING
    };
    descriptor_pool_info.setPoolSizes(pool_sizes);

    vk::DescriptorPool descriptor_pool = state.device.createDescriptorPool(descriptor_pool_info);
    state.frame_descriptor_pools.push_back(descriptor_pool);

    // allocate all the descriptor sets
    const vk::DescriptorSetLayout set_layout = state.pipeline_cache.attachments_layout;
    std::vector<vk::DescriptorSetLayout> layouts(DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING, set_layout);
    vk::DescriptorSetAllocateInfo descr_set_info{
        .descriptorPool = descriptor_pool
    };
    descr_set_info.setSetLayouts(layouts);
    auto descriptor_sets = state.device.allocateDescriptorSets(descr_set_info);

    // distribute them among all frames
    for (int frame_idx = 0; frame_idx < MAX_FRAMES_RENDERING; frame_idx++) {
        FrameDescriptor &frame_descr = state.frames[frame_idx].color_descriptor;

        // insert DESCRIPTOR_PACK_SIZE in each frame descriptor
        auto descr_it = descriptor_sets.begin() + frame_idx * DESCRIPTOR_PACK_SIZE;
        frame_descr.sets.insert(frame_descr.sets.end(), descr_it, descr_it + DESCRIPTOR_PACK_SIZE);
    }

    return frame_descriptor.sets[frame_descriptor.descriptors_idx++];
}

void VKContext::start_render_pass(bool create_descriptor_set, bool maskupdate) {
    if (in_renderpass) {
        LOG_ERROR("Starting render pass while already in render pass");
        return;
    }

    if (!is_recording)
        start_recording();

    vk::ImageAspectFlags macroblock_clear;
    if (!maskupdate && state.features.use_mask_bit && render_target->has_macroblock_sync && !ignore_macroblock) {
        // Only the first pass may discard the attachment; later new blocks need a local clear.
        const uint16_t macroblock_bit = 1U << (last_macroblock_x + 4 * last_macroblock_y);
        is_first_scene_draw = (initialized_macroblocks & macroblock_bit) == 0;
        const bool first_macroblock = initialized_macroblocks == 0;
        if (first_macroblock) {
            current_render_pass = initial_render_pass;
            current_render_pass_has_raw_attachment = initial_render_pass_has_raw_attachment;
        } else {
            current_render_pass = state.pipeline_cache.retrieve_render_pass(current_color_format, true, true, true, !record.color_surface.data, false,
                record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16, &current_render_pass_has_raw_attachment);
        }
        if (is_first_scene_draw && !first_macroblock)
            macroblock_clear = initial_depth_stencil_clear;
        initialized_macroblocks |= macroblock_bit;
    }

    curr_renderpass_info = vk::RenderPassBeginInfo{
        .renderPass = maskupdate ? state.pipeline_cache.retrieve_mask_render_pass() : current_render_pass,
        .framebuffer = maskupdate ? render_target->mask_framebuffer : current_framebuffer
    };

    if (render_target->has_macroblock_sync && !ignore_macroblock) {
        // set the render area to the correct macroblock
        curr_renderpass_info.renderArea = vk::Rect2D{
            .offset = {
                last_macroblock_x * render_target->macroblock_width,
                last_macroblock_y * render_target->macroblock_height },
            .extent = { render_target->macroblock_width, render_target->macroblock_height }
        };
    } else {
        // the framebuffer is smaller than the render target when its surfaces are
        const bool own_framebuffer = !maskupdate && current_framebuffer_extent.width;
        // and a smaller scene leaves the rest of its images as it is
        const auto [drawn_width, drawn_height] = get_drawn_size();
        const uint32_t width = state.scale_size(drawn_width);
        const uint32_t height = state.scale_size(drawn_height);
        curr_renderpass_info.renderArea = vk::Rect2D{
            .offset = { 0, 0 },
            .extent = {
                own_framebuffer ? std::min<uint32_t>(width, current_framebuffer_extent.width) : width,
                own_framebuffer ? std::min<uint32_t>(height, current_framebuffer_extent.height) : height }
        };
    }

    const vk::Extent2D framebuffer_extent = maskupdate
        ? vk::Extent2D{ render_target->mask.width, render_target->mask.height }
        : current_framebuffer_extent;
    auto &render_area = curr_renderpass_info.renderArea;
    render_area.offset.x = std::clamp(render_area.offset.x, 0, static_cast<int32_t>(framebuffer_extent.width));
    render_area.offset.y = std::clamp(render_area.offset.y, 0, static_cast<int32_t>(framebuffer_extent.height));
    render_area.extent.width = std::min(render_area.extent.width, framebuffer_extent.width - render_area.offset.x);
    render_area.extent.height = std::min(render_area.extent.height, framebuffer_extent.height - render_area.offset.y);

    // only the depth-stencil attachment may be clear if not force loaded
    std::array<vk::ClearValue, 3> curr_clear_values{};
    curr_clear_values[1].depthStencil = vk::ClearDepthStencilValue{
        .depth = record.depth_stencil_surface.background_depth,
        .stencil = record.depth_stencil_surface.stencil
    };
    curr_clear_values[2] = curr_clear_values[1];
    if (!maskupdate)
        curr_renderpass_info.setClearValues(curr_clear_values);
    render_cmd.beginRenderPass(curr_renderpass_info, vk::SubpassContents::eInline);
    if (macroblock_clear && render_area.extent.width && render_area.extent.height) {
        const vk::ClearAttachment clear{ .aspectMask = macroblock_clear, .clearValue = curr_clear_values[1] };
        const vk::ClearRect rect{ .rect = render_area, .layerCount = 1 };
        render_cmd.clearAttachments(clear, rect);
    }
    if (!maskupdate && is_first_scene_draw && !initial_depth_load)
        scene_wrote_depth = true;

    // set the renderpass info ready in case we need to switch between classic and framebuffer fetch usage
    curr_renderpass_info.setClearValues(nullptr);
    last_draw_was_framebuffer_fetch = false;

    refresh_pipeline = true;
    current_pipeline = nullptr;
    in_renderpass = true;
    has_recorded_render_pass = true;
    in_maskupdate_pass = maskupdate;

    if (!create_descriptor_set)
        return;

    // update the rendertarget descriptor set
    write_rendertarget_descriptors();
}

void VKContext::write_rendertarget_descriptors() {
    // a set already bound by recorded draws can't be updated, so always use a new one
    rendertarget_set = retrieve_color_descriptor(state, state.frame().color_descriptor);

    // update descriptor set for the whole scene with the color attachment
    vk::WriteDescriptorSet write_descr{
        .dstSet = rendertarget_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorType = state.features.support_shader_interlock ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eInputAttachment,
    };
    // the color surface is only a storage image once a draw with shader interlock needs it
    if (!state.features.support_shader_interlock || current_color_base_image->has_storage) {
        const vk::DescriptorImageInfo descr_color_info{
            .sampler = nullptr,
            .imageView = state.features.support_shader_interlock ? current_color_base_image->view : current_color_view,
            .imageLayout = vk::ImageLayout::eGeneral,
        };
        write_descr.setImageInfo(descr_color_info);
        state.device.updateDescriptorSets(write_descr, {});
    }

    if (state.features.preserve_f16_nan_as_u16) {
        const auto raw = current_color_surface ? current_color_surface->raw_image.get() : nullptr;
        const vk::DescriptorImageInfo raw_info{
            .imageView = raw ? raw->view : state.default_raw_image.view,
            .imageLayout = vk::ImageLayout::eGeneral
        };
        write_descr.dstBinding = 3;
        write_descr.descriptorType = vk::DescriptorType::eStorageImage;
        write_descr.setImageInfo(raw_info);
        state.device.updateDescriptorSets(write_descr, {});
        write_descr.dstBinding = 4;
        write_descr.descriptorType = vk::DescriptorType::eInputAttachment;
        state.device.updateDescriptorSets(write_descr, {});
    }

    if (state.features.use_mask_bit) {
        vk::DescriptorImageInfo mask_info{
            .imageView = render_target->mask.view ? render_target->mask.view : state.default_mask.view,
            .imageLayout = vk::ImageLayout::eGeneral
        };
        write_descr.dstBinding = 1;
        write_descr.descriptorType = vk::DescriptorType::eStorageImage;
        write_descr.setImageInfo(mask_info);
        state.device.updateDescriptorSets(write_descr, {});
        if (state.features.support_shader_interlock) {
            const vk::DescriptorImageInfo input_info{
                .imageView = current_color_view,
                .imageLayout = vk::ImageLayout::eGeneral
            };
            write_descr.dstBinding = 2;
            write_descr.descriptorType = vk::DescriptorType::eInputAttachment;
            write_descr.setImageInfo(input_info);
            state.device.updateDescriptorSets(write_descr, {});
        }
    }
}

void VKContext::clear_mask() {
    const bool initialized = render_target->mask.layout != vkutil::ImageLayout::Undefined;
    vk::ImageMemoryBarrier mask_barrier{
        .srcAccessMask = initialized ? vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderRead : vk::AccessFlags(),
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = initialized ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = render_target->mask.image,
        .subresourceRange = vkutil::color_subresource_range
    };
    render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader,
        vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, mask_barrier);
    const float initial_mask = render_target->mask_initial_value;
    const vk::ClearColorValue mask_clear{
        .float32 = std::array<float, 4>{ initial_mask, initial_mask, initial_mask, initial_mask }
    };
    render_cmd.clearColorImage(render_target->mask.image, vk::ImageLayout::eTransferDstOptimal, mask_clear, vkutil::color_subresource_range);
    mask_barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
    mask_barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite;
    mask_barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
    mask_barrier.newLayout = vk::ImageLayout::eGeneral;
    render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {}, mask_barrier);
    render_target->mask.layout = vkutil::ImageLayout::StorageImage;
    render_target->mask_clear_pending = false;
}

void VKContext::refresh_scene_framebuffers() {
    Framebuffer &framebuffer = state.surface_cache.retrieve_framebuffer_handle(mem, render_target, scene_color_surface, scene_ds_surface,
        current_render_pass, current_shader_interlock_pass, current_color_view, current_ds_view);
    current_shader_interlock_framebuffer = framebuffer.shader_interlock;
    current_color_base_image = framebuffer.base_image;
    current_framebuffer = framebuffer.standard;
}

void VKContext::stop_render_pass() {
    if (!in_renderpass) {
        LOG_ERROR("Stopping render pass while not in render pass");
        return;
    }

    // do this before ending the render pass
    end_visibility_query();

    render_cmd.endRenderPass();

    in_renderpass = false;
    in_maskupdate_pass = false;
}

void VKContext::count_visible_samples(const std::optional<VisibilityQuery> &visibility) {
    if (is_in_query && visibility && visibility->counter == visibility_queries.back().counter && visibility->increment == visibility_queries.back().increment)
        return;
    end_visibility_query();
    if (!visibility)
        return;

    const uint32_t query = state.get_free_query();
    visibility_queries.push_back({ visibility->counter, visibility->increment, query });
    const auto [pool, slot] = state.find_query(query);
    prerender_cmd.resetQueryPool(pool, slot, 1);
    // Without precise queries the count of a device can be wrong, but it is never 0 for visible samples
    const vk::QueryControlFlags flags = (visibility->increment && state.physical_device_features.occlusionQueryPrecise)
        ? vk::QueryControlFlagBits::ePrecise
        : vk::QueryControlFlags();
    render_cmd.beginQuery(pool, slot, flags);
    is_in_query = true;
}

void VKContext::end_visibility_query() {
    if (!is_in_query)
        return;
    const auto [pool, slot] = state.find_query(visibility_queries.back().query);
    render_cmd.endQuery(pool, slot);
    is_in_query = false;
}

void VKContext::stop_recording(bool submit, SurfaceStore *store) {
    if (!is_recording) {
        LOG_ERROR("Stopping recording while not recording");
        return;
    }

    // a mask update pass cannot clear the depth stencil
    if (is_first_scene_draw && initial_depth_stencil_clear && in_maskupdate_pass)
        stop_render_pass();
    // Without draws the scene leaves the depth stencil as it was
    if (scene_has_draws && is_first_scene_draw && initial_depth_stencil_clear && !in_renderpass) {
        // no macroblock may be selected, clear the whole target then
        const bool previous_ignore_macroblock = ignore_macroblock;
        if (last_macroblock_x == static_cast<uint16_t>(~0))
            ignore_macroblock = true;
        start_render_pass(false);
        ignore_macroblock = previous_ignore_macroblock;
    }

    state.surface_cache.flush_all_pending_casts();
    if (in_renderpass)
        stop_render_pass();

    state.surface_cache.flush_scene_writes();

    if (store)
        state.surface_cache.start_color_store(render_cmd, *store);

    prerender_cmd.end();
    render_cmd.end();

    // the prerender cmd must be submitted before the render cmd, the pipeline barriers do the rest
    cmdbuffers_to_submit.push_back(prerender_cmd);
    cmdbuffers_to_submit.push_back(render_cmd);

    render_cmd = nullptr;
    prerender_cmd = nullptr;
    is_recording = false;

    if (!submit)
        return;

    vk::Fence fence = next_fence;
    next_fence = nullptr;

    vk::SubmitInfo submit_info{};
    submit_info.setCommandBuffers(cmdbuffers_to_submit);

    try {
        std::lock_guard<std::mutex> lock(state.queue_mutex);
        state.general_queue.submit(submit_info, fence);
    } catch (const vk::DeviceLostError &) {
        state.report_device_lost("game queue submit");
        throw;
    }
    cmdbuffers_to_submit.clear();
    state.frame().rendered_fences.push_back(fence);
    // the ring buffers (info uniforms in every mode) release this work's data once the fence signals
    if (fence)
        pending_submissions.push_back({ fence, ring_heads() });
    info_blocks_stale = true;

    // the GPU writes to guest memory itself when it is mapped
    if (state.features.enable_memory_mapping || store || !visibility_queries.empty())
        state.completions.push(GpuWait{ reinterpret_cast<uint64_t>(static_cast<VkFence>(fence)) });
}

void VKContext::check_for_macroblock_change(bool is_draw) {
    if (!render_target->has_macroblock_sync)
        return;

    if (!ignore_macroblock && (scissor.extent.width > render_target->macroblock_width || scissor.extent.height > render_target->macroblock_height)) {
        // flower does not specify a scissor adapted to the current macroblock
        // so fallback to the slow path (one scene per draw, can't really do better)
        // TODO: with the feedback loop extension we can do better
        ignore_macroblock = true;
        // Preserve the initial load/clear; subsequent draws must load the stored depth/stencil.
        if (!is_first_scene_draw)
            current_render_pass = state.pipeline_cache.retrieve_render_pass(current_color_format, true, true, true, !record.color_surface.data, false,
                record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16, &current_render_pass_has_raw_attachment);
    }

    // use the scissor to know in which macroblock we are
    uint16_t curr_macroblock_x = scissor.offset.x / render_target->macroblock_width;
    uint16_t curr_macroblock_y = scissor.offset.y / render_target->macroblock_height;

    if ((ignore_macroblock && is_draw) || curr_macroblock_x != last_macroblock_x || curr_macroblock_y != last_macroblock_y) {
        // we changed the current macroblock, restart the renderpass
        last_macroblock_x = curr_macroblock_x;
        last_macroblock_y = curr_macroblock_y;
        if (scene_has_drawn)
            scene_macroblock_flushed = true;

        if (in_renderpass) {
            if (state.features.use_texture_viewport) {
                // no need to copy the texture after this renderpass
                stop_render_pass();
            } else {
                stop_recording(false);
                start_recording();
            }
        }
    }
}

void VKContext::release_completed_submissions(const std::vector<vk::Fence> &fences) {
    while (!pending_submissions.empty()
        && std::ranges::find(fences, pending_submissions.front().fence) != fences.end()) {
        release_rings(pending_submissions.front().heads);
        pending_submissions.pop_front();
    }
}

bool VKContext::wait_oldest_submission() {
    if (pending_submissions.empty())
        return false;
    const PendingSubmission oldest = pending_submissions.front();
    pending_submissions.pop_front();
    if (state.device.waitForFences(oldest.fence, VK_TRUE, std::numeric_limits<uint64_t>::max()) != vk::Result::eSuccess) {
        // the GPU may still read this data, keep it
        LOG_ERROR("Could not wait for a submission fence to free ring buffer space");
        return true;
    }
    release_rings(oldest.heads);
    return true;
}

void new_frame(VKState &state) {
    // a frame can end while a scene is open, what is recorded of the scene so far belongs to that frame
    const auto open_scene = std::ranges::find(state.contexts, true, &VKContext::is_recording);
    if (open_scene != state.contexts.end())
        (*open_scene)->stop_recording();

    state.frame().completion_position = state.completions.position();

    state.frame_timestamp++;
    state.current_frame_idx = state.frame_timestamp % MAX_FRAMES_RENDERING;

    vk::Device device = state.device;
    FrameObject &frame = state.frame();

    // wait on all fences still present to make sure
    if (!frame.rendered_fences.empty()) {
        // wait for the fences, then reset them
        // the completion thread may still use them
        state.completions.finish(frame.completion_position);

        // Some Windows AMD drivers return VK_ERROR_UNKNOWN for more than 64 fences.
        // Wait-all with an infinite timeout can be split safely.
        constexpr size_t max_batch = 64;

        // it only waits for the fences of the scenes it has work for
        const auto &fences = frame.rendered_fences;
        for (size_t first = 0; first < fences.size(); first += max_batch) {
            const auto count = static_cast<uint32_t>(std::min(max_batch, fences.size() - first));
            const vk::ArrayProxy<const vk::Fence> batch(count, fences.data() + first);
            const auto result = device.waitForFences(batch, VK_TRUE, std::numeric_limits<uint64_t>::max());
            if (result != vk::Result::eSuccess) {
                LOG_ERROR("Could not wait for fences.");
                assert(false);
                return;
            }
        }

        // these submissions are done: release their ring data before their fences get reset and reused
        // (every context, they share the fences of the frame)
        for (VKContext *other : state.contexts)
            other->release_completed_submissions(frame.rendered_fences);

        // reset the fences in both case (the completion thread does not do that as they can still be used)
        device.resetFences(frame.rendered_fences);
        frame.rendered_fences.clear();
    }

    device.resetCommandPool(frame.prerender_pool);
    device.resetCommandPool(frame.render_pool);

    // set the position in the used descriptor queue back to the beginning
    for (int i = 0; i < 16; i++) {
        frame.vert_descriptors[i].descriptors_idx = 0;
        frame.frag_descriptors[i].descriptors_idx = 0;
    }
    frame.color_descriptor.descriptors_idx = 0;
    frame.typeless_descriptor.descriptors_idx = 0;

    // deferred destruction of the objects
    frame.destroy_queue.destroy_objects();

    for (VKContext *context : state.contexts) {
        context->last_vert_texture_count = ~0;
        context->last_frag_texture_count = ~0;
    }

    frame.frame_timestamp = state.frame_timestamp;

    if (open_scene != state.contexts.end())
        (*open_scene)->start_recording();
}

} // namespace renderer::vulkan

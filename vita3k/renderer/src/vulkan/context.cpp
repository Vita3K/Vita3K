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
#include <renderer/functions.h>
#include <shader/spirv_recompiler.h>

#include <util/log.h>
#include <util/overloaded.h>

#include <algorithm>

namespace renderer::vulkan {

void VKState::wait_thread_function(const MemState &mem) {
    mark_renderer_thread();
    // try to wait for multiple fences at the same time if possible
    std::vector<vk::Fence> fences;

    auto wait_for_fences = [&]() -> bool {
        while (!fences.empty()) {
            // timeout so we can check for shutdown
            auto result = this->wait_for_fences(fences, 100'000'000ULL);
            if (result == vk::Result::eSuccess) {
                // don't reset them
                fences.clear();
                return true;
            }
            if (result == vk::Result::eTimeout) {
                if (request_queue.is_aborted()) {
                    fences.clear();
                    return false;
                }
                continue;
            }
            LOG_ERROR("Could not wait for fences.");
            assert(false);
            fences.clear();
            return false;
        }
        return !request_queue.is_aborted();
    };

    while (true) {
        auto wait_request = request_queue.pop();

        if (!wait_request)
            break;

        std::visit(overloaded{
                       [&](FenceWaitRequest &request) {
                           fences.push_back(request.fence);
                       },
                       [&](FenceBarrierRequest &request) {
                           request.completion->set_value(wait_for_fences());
                       },
                       [&](NotificationRequest &request) {
                           if (request.notifications[0].address || request.notifications[1].address) {
                               wait_for_fences();

                               // same as in handle_sync_surface_data
                               std::unique_lock<std::mutex> lock(notification_mutex);

                               if (request.notifications[0].address)
                                   *request.notifications[0].address.get(mem) = request.notifications[0].value;
                               if (request.notifications[1].address)
                                   *request.notifications[1].address.get(mem) = request.notifications[1].value;

                               // unlocking before a notify should be faster
                               lock.unlock();
                               notification_ready.notify_all();
                           }
                       },
                       [&](FrameDoneRequest &request) {
                           wait_for_fences();

                           // don't reset them, the reset will be done in the new_frame function
                           // and these fences can still be waited for during texture uploading
                           std::unique_lock<std::mutex> lock(new_frame_mutex);
                           last_frame_waited = request.frame_timestamp;
                           lock.unlock();
                           new_frame_condv.notify_one();
                       },
                       [&](BufferSyncRequest &request) {
                           wait_for_fences();
                           auto mem_it = mapped_memories.lower_bound(request.location);
                           if (mem_it == mapped_memories.end() || static_cast<uint64_t>(mem_it->first) + mem_it->second.size < static_cast<uint64_t>(request.location) + request.size) {
                               LOG_ERROR("Buffer Sync request for {}-{} is not fully mapped", log_hex(request.location), log_hex(request.location + request.size));
                               return;
                           }
                           uint8_t *src = reinterpret_cast<uint8_t *>(std::get<vkutil::Buffer>(mem_it->second.buffer_impl).mapped_data);
                           src += request.location - mem_it->first;
                           const SurfaceSyncWriteScope internal_write;
                           uint8_t *dst = Ptr<uint8_t>(request.location).get(mem);
                           if (request.row_stride) {
                               for (uint32_t row = 0; row < request.row_count; ++row) {
                                   memcpy(dst, src, request.row_bytes);
                                   src += request.row_stride;
                                   dst += request.row_stride;
                               }
                           } else {
                               memcpy(dst, src, request.size);
                           }
                       },
                       [&](PostSurfaceSyncRequest &request) {
                           wait_for_fences();
                           surface_cache.perform_post_surface_sync(mem, request.cache_info);
                       },
                       [&](SyncSignalRequest &request) {
                           wait_for_fences();

                           renderer::subject_done(request.sync, request.timestamp);
                       },
                       [&](CallbackRequest &request) {
                           if (request.callback) {
                               (*request.callback)();
                               delete request.callback;
                           }
                       } },
            *wait_request);
    }
}

bool VKState::wait_for_gpu_requests() {
    auto completion = std::make_shared<std::promise<bool>>();
    auto result = completion->get_future();
    if (!request_queue.push(FenceBarrierRequest{ completion })) {
        LOG_ERROR("Cannot synchronize GPU requests: queue is stopping");
        return false;
    }
    while (result.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
        if (request_queue.is_aborted())
            return false;
    }
    return result.get();
}

bool VKState::sync_process_buffer(MemState &mem, const BufferSyncRequest &request) {
    const auto process = process_mapped_memories.find(&mem);
    if (process == process_mapped_memories.end()) {
        LOG_ERROR("No Vulkan buffer mappings for secondary surface synchronization");
        return false;
    }
    const auto mapping = process->second.lower_bound(request.location);
    if (mapping == process->second.end() || uint64_t(mapping->first) + mapping->second.size < uint64_t(request.location) + request.size
        || (request.row_stride && (!request.row_count || request.row_bytes > request.row_stride || uint64_t(request.row_count - 1) * request.row_stride + request.row_bytes > request.size))) {
        LOG_ERROR("Secondary Vulkan buffer sync range {} size {} is invalid or unmapped", log_hex(request.location), request.size);
        return false;
    }
    const GuestMemoryRange range{ request.location, request.size };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("Secondary Vulkan buffer sync destination {} is invalid", log_hex(request.location));
        return false;
    }
    const auto *source = static_cast<const uint8_t *>(std::get<vkutil::Buffer>(mapping->second.buffer_impl).mapped_data)
        + request.location - mapping->first;
    const SurfaceSyncWriteScope internal_write;
    const auto copy_range = [&](uint32_t offset, uint32_t size) {
        constexpr uint32_t guest_page_size = 4096;
        while (size) {
            const Address address = request.location + offset;
            const uint32_t chunk = std::min(size, guest_page_size - (address & (guest_page_size - 1)));
            std::memcpy(Ptr<uint8_t>(address).get(mem), source + offset, chunk);
            offset += chunk;
            size -= chunk;
        }
    };
    if (request.row_stride) {
        for (uint32_t row = 0; row < request.row_count; ++row)
            copy_range(row * request.row_stride, request.row_bytes);
    } else {
        copy_range(0, request.size);
    }
    unpin_guest_memory(mem, pin);
    return true;
}

void set_context(VKContext &context, MemState &mem, VKRenderTarget *rt, const FeatureState &features) {
    context.state.surface_cache.resolve_ds_scene_end(mem, context.scene_wrote_depth);
    context.scene_wrote_depth = false;
    context.scene_has_drawn = false;
    context.scene_macroblock_flushed = false;
    context.render_target = rt;
    context.scene_timestamp++;
    context.gxm_scene_id++;
    context.state.texture_cache.current_scene_timestamp = context.scene_timestamp;

    SceGxmColorSurface *color_surface_fin = &context.record.color_surface;
    // set these values for the pipeline cache
    context.record.color_base_format = gxm::get_base_format(color_surface_fin->colorFormat);
    context.record.is_gamma_corrected = static_cast<bool>(color_surface_fin->gamma);
    vk::Format vk_format = color::translate_surface_format(context.record.color_base_format,
        context.state.support_native_rgba4_surface, features.support_shader_interlock);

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

    if (rt->multisample_mode && !context.record.color_surface.downscale) {
        // using MSAA without downscaling, emulate this as best as we can by multiplying the width and height of the render target by 2
        rt->width *= 2;
        rt->height *= 2;
    }

    SceGxmDepthStencilSurface *ds_surface_fin = &context.record.depth_stencil_surface;
    // Only memoryless depth/stencil surfaces use the transient attachment.
    if (!ds_surface_fin->depth_data && !ds_surface_fin->stencil_data) {
        ds_surface_fin = nullptr;
    }

    VKState &state = context.state;
    context.scene_color_surface = color_surface_fin;
    context.scene_ds_surface = ds_surface_fin;
    context.start_recording(true);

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
    } else {
        force_load = state.surface_cache.begin_depth_stencil_scene(mem, *ds_surface_fin);
    }
    if (context.state.features.support_shader_interlock || features.use_mask_bit || rt->has_macroblock_sync)
        // Preserve depth/stencil when a mask update or macroblock sync splits the scene.
        force_store = true;
    bool depth_load = force_load;
    if (ds_surface_fin) {
        const bool game_stores = context.record.depth_stencil_surface.force_store;
        const bool depth_content_valid = state.surface_cache.begin_ds_scene_depth_check(mem, *ds_surface_fin, game_stores, context.record.color_surface.data.address());
        if (game_stores && !depth_content_valid)
            depth_load = false;
    }
    context.initial_depth_load = depth_load;
    context.current_render_pass = context.state.pipeline_cache.retrieve_render_pass(vk_format, depth_load, force_load, force_store, color_surface_fin == nullptr, false,
        context.record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16);
    context.initial_render_pass = context.current_render_pass;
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

void VKContext::start_recording(bool first_in_scene) {
    if (is_recording) {
        LOG_ERROR("Attempt to start recording while already recording");
        return;
    }

    if (render_target == nullptr) {
        LOG_ERROR("Recording started without a set command buffer");
        return;
    }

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

        // we only use one fence per scene anyway
        vk::FenceCreateInfo fence_info{};
        // make sure the next fence used is the one we created (but only if this is the first recording of the scene)
        auto fence_insert_it = render_target->fences.begin() + render_target->fence_idx;
        if (!first_in_scene)
            fence_insert_it++;
        render_target->fences.insert(fence_insert_it, state.device.createFence(fence_info));
    }

    if (next_fence == nullptr) {
        next_fence = render_target->fences[render_target->fence_idx];
        // only increase the fence index if we used the previous one
        render_target->fence_idx = (render_target->fence_idx + 1) % render_target->fences.size();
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
    render_cmd.setScissor(0, scissor);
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
        current_render_pass = first_macroblock ? initial_render_pass : state.pipeline_cache.retrieve_render_pass(current_color_format, true, true, true, !record.color_surface.data, false, record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16);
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
        curr_renderpass_info.renderArea = vk::Rect2D{
            .offset = { 0, 0 },
            .extent = {
                own_framebuffer ? std::min<uint32_t>(render_target->width, current_framebuffer_extent.width) : render_target->width,
                own_framebuffer ? std::min<uint32_t>(render_target->height, current_framebuffer_extent.height) : render_target->height }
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

void VKContext::begin_visibility_query() {
    constexpr uint32_t queries_per_pool = 256;
    const uint32_t slot = static_cast<uint32_t>(visibility_queries.size() % queries_per_pool);
    if (slot == 0) {
        const vk::QueryPoolCreateInfo info{ .queryType = vk::QueryType::eOcclusion, .queryCount = queries_per_pool };
        visibility_query_pools.push_back(state.device.createQueryPool(info));
        prerender_cmd.resetQueryPool(visibility_query_pools.back(), 0, queries_per_pool);
    }
    const auto pool = visibility_query_pools.back();
    visibility_queries.push_back({ current_visibility_buffer, static_cast<uint32_t>(current_query_idx), is_query_op_increment, pool, slot });
    const vk::QueryControlFlags flags = (is_query_op_increment && state.physical_device_features.occlusionQueryPrecise)
        ? vk::QueryControlFlagBits::ePrecise
        : vk::QueryControlFlags();
    render_cmd.beginQuery(pool, slot, flags);
    is_in_query = true;
}

void VKContext::end_visibility_query() {
    if (!is_in_query)
        return;
    const auto &query = visibility_queries.back();
    render_cmd.endQuery(query.pool, query.slot);
    is_in_query = false;
}

void VKContext::resolve_visibility_queries() {
    if (visibility_queries.empty())
        return;

    if (!visibility_pipeline) {
        const auto code = shader::create_visibility_reduce_shader();
        const vk::ShaderModuleCreateInfo shader_info{ .codeSize = code.size() * sizeof(uint32_t), .pCode = code.data() };
        visibility_shader = state.device.createShaderModule(shader_info);
        const vk::DescriptorSetLayoutBinding binding{ 0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute };
        vk::DescriptorSetLayoutCreateInfo descriptor_info{};
        descriptor_info.setBindings(binding);
        visibility_descriptor_layout = state.device.createDescriptorSetLayout(descriptor_info);
        const vk::PushConstantRange constants{ vk::ShaderStageFlagBits::eCompute, 0, 2 * sizeof(uint32_t) };
        vk::PipelineLayoutCreateInfo layout_info{};
        layout_info.setSetLayouts(visibility_descriptor_layout);
        layout_info.setPushConstantRanges(constants);
        visibility_pipeline_layout = state.device.createPipelineLayout(layout_info);
        const vk::ComputePipelineCreateInfo pipeline_info{
            .stage = { .stage = vk::ShaderStageFlagBits::eCompute, .module = visibility_shader, .pName = "main" },
            .layout = visibility_pipeline_layout
        };
        const auto result = state.device.createComputePipeline(nullptr, pipeline_info);
        if (result.result != vk::Result::eSuccess) {
            LOG_ERROR("Cannot create visibility reduction pipeline: {}", vk::to_string(result.result));
            throw std::runtime_error("Cannot create visibility reduction pipeline");
        }
        visibility_pipeline = result.value;
    }

    std::map<std::pair<Address, uint32_t>, std::vector<const VisibilityQuery *>> groups;
    for (const auto &query : visibility_queries)
        groups[{ query.buffer->address, query.index }].push_back(&query);

    const vk::DeviceSize result_offset = visibility_queries.size() * 2 * sizeof(uint32_t);
    const vk::DeviceSize size = result_offset + groups.size() * 4 * sizeof(uint32_t);
    if (size > state.physical_device_properties.limits.maxStorageBufferRange) {
        LOG_ERROR("Visibility reduction requires {} bytes, exceeding the GPU storage buffer range", size);
        throw std::runtime_error("Visibility reduction exceeds GPU storage buffer range");
    }
    vkutil::Buffer scratch(size);
    scratch.init_buffer(vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc);

    const vk::DescriptorPoolSize pool_size{ vk::DescriptorType::eStorageBuffer, 1 };
    vk::DescriptorPoolCreateInfo pool_info{ .maxSets = 1 };
    pool_info.setPoolSizes(pool_size);
    auto descriptor_pool = state.device.createDescriptorPool(pool_info);
    vk::DescriptorSetAllocateInfo allocation{ .descriptorPool = descriptor_pool };
    allocation.setSetLayouts(visibility_descriptor_layout);
    const auto descriptor = state.device.allocateDescriptorSets(allocation)[0];
    const vk::DescriptorBufferInfo buffer_info{ scratch.buffer, 0, size };
    vk::WriteDescriptorSet write{ .dstSet = descriptor, .dstBinding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer };
    write.setBufferInfo(buffer_info);
    state.device.updateDescriptorSets(write, {});

    uint32_t cursor = 0;
    vk::DeviceSize header_offset = result_offset;
    for (const auto &[key, queries] : groups) {
        const std::array<uint32_t, 2> header{ cursor, static_cast<uint32_t>(queries.size()) };
        render_cmd.updateBuffer(scratch.buffer, header_offset, sizeof(header), header.data());
        auto &buffer = *queries.front()->buffer;
        const auto previous_scene = buffer.result_scenes.find(key.second);
        if (previous_scene != buffer.result_scenes.end() && previous_scene->second == gxm_scene_id) {
            const vk::BufferCopy copy{ buffer.buffer_offset + key.second * sizeof(uint32_t), header_offset + 8, sizeof(uint32_t) };
            render_cmd.copyBuffer(buffer.gpu_buffer, scratch.buffer, copy);
        } else {
            const uint32_t zero = 0;
            render_cmd.updateBuffer(scratch.buffer, header_offset + 8, sizeof(zero), &zero);
        }
        buffer.result_scenes[key.second] = gxm_scene_id;
        header_offset += 4 * sizeof(uint32_t);
        for (const auto *query : queries) {
            const uint32_t increment = query->increment;
            render_cmd.updateBuffer(scratch.buffer, cursor * 8 + 4, sizeof(increment), &increment);
            render_cmd.copyQueryPoolResults(query->pool, query->slot, 1, scratch.buffer, cursor * 8,
                sizeof(uint32_t), vk::QueryResultFlagBits::eWait);
            ++cursor;
        }
    }
    const vk::MemoryBarrier input_barrier{ .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite };
    render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, input_barrier, {}, {});
    render_cmd.bindPipeline(vk::PipelineBindPoint::eCompute, visibility_pipeline);
    render_cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, visibility_pipeline_layout, 0, descriptor, {});
    const std::array<uint32_t, 2> constants{ static_cast<uint32_t>(result_offset / sizeof(uint32_t)), static_cast<uint32_t>(groups.size()) };
    render_cmd.pushConstants(visibility_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(constants), constants.data());
    render_cmd.dispatch((constants[1] + 63) / 64, 1, 1);
    const vk::MemoryBarrier output_barrier{ .srcAccessMask = vk::AccessFlagBits::eShaderWrite, .dstAccessMask = vk::AccessFlagBits::eTransferRead };
    render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer, {}, output_barrier, {}, {});
    vk::DeviceSize offset = result_offset + 3 * sizeof(uint32_t);
    for (const auto &[key, queries] : groups) {
        const auto &buffer = *queries.front()->buffer;
        const vk::BufferCopy copy{ offset, buffer.buffer_offset + key.second * sizeof(uint32_t), sizeof(uint32_t) };
        render_cmd.copyBuffer(scratch.buffer, buffer.gpu_buffer, copy);
        visibility_sync_ranges.push_back({ buffer.address + key.second * uint32_t{ 4 }, sizeof(uint32_t) });
        offset += 4 * sizeof(uint32_t);
    }
    const vk::MemoryBarrier destination_barrier{ .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite };
    render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, destination_barrier, {}, {});
    state.frame().destroy_queue.add_buffer(scratch);
    state.frame().destroy_queue.add(descriptor_pool);
    for (auto &pool : visibility_query_pools)
        state.frame().destroy_queue.add(pool);
    visibility_query_pools.clear();
    visibility_queries.clear();
}

void VKContext::stop_recording(const SceGxmNotification &notif1, const SceGxmNotification &notif2, bool submit) {
    if (!is_recording) {
        LOG_ERROR("Stopping recording while not recording");
        return;
    }

    // a mask update pass cannot clear the depth stencil
    if (is_first_scene_draw && initial_depth_stencil_clear && in_maskupdate_pass)
        stop_render_pass();
    if (is_first_scene_draw && initial_depth_stencil_clear && !in_renderpass) {
        // a scene without draws has no macroblock selected, clear the whole target
        const bool previous_ignore_macroblock = ignore_macroblock;
        if (last_macroblock_x == static_cast<uint16_t>(~0))
            ignore_macroblock = true;
        start_render_pass(false);
        ignore_macroblock = previous_ignore_macroblock;
    }

    state.surface_cache.flush_all_pending_casts();
    if (in_renderpass)
        stop_render_pass();

    resolve_visibility_queries();
    state.surface_cache.flush_scene_writes();

    ColorSurfaceCacheInfo *surface_info = nullptr;
    if (state.features.enable_memory_mapping && !state.disable_surface_sync && submit)
        surface_info = state.surface_cache.perform_surface_sync(mem);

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

    if (render_target->multisample_mode && !record.color_surface.downscale) {
        // revert changes made in set_context
        render_target->width /= 2;
        render_target->height /= 2;
    }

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

    if (state.features.enable_memory_mapping) {
        // send it to the wait queue
        if (!state.request_queue.push(FenceWaitRequest{ fence })) {
            LOG_ERROR("Cannot queue Vulkan scene fence during shutdown");
            return;
        }

        const bool secondary = &mem != state.mem;
        if (secondary && !state.wait_for_gpu_requests()) {
            LOG_ERROR("Failed to wait for secondary Vulkan scene");
            return;
        }

        if (state.mapping_method == MappingMethod::DoubleBuffer) {
            // sync all the visibility buffers
            for (const auto &range : visibility_sync_ranges) {
                if (secondary) {
                    if (!state.sync_process_buffer(mem, range))
                        return;
                } else {
                    state.request_queue.push(range);
                }
            }
        }

        if (!state.surface_cache.queue_surface_sync_completion(mem, surface_info))
            return;

        if (notif1.address || notif2.address) {
            if (secondary) {
                const SceGxmNotification notifications[] = { notif1, notif2 };
                std::unique_lock lock(state.notification_mutex);
                for (const auto &notification : notifications) {
                    if (!notification.address)
                        continue;
                    const Address address = notification.address.address();
                    if (address % alignof(uint32_t) || !write_guest_memory(mem, address, &notification.value, sizeof(notification.value))) {
                        LOG_ERROR("Invalid secondary Vulkan notification destination {}", log_hex(address));
                        continue;
                    }
                }
                lock.unlock();
                state.notification_ready.notify_all();
            } else {
                NotificationRequest request = {
                    .notifications = { notif1, notif2 },
                };
                state.request_queue.push(request);
            }
        }
    }
    visibility_sync_ranges.clear();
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
                record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16);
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
                SceGxmNotification empty_notification{};
                stop_recording(empty_notification, empty_notification, false);
                start_recording();
                scene_timestamp++;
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

void new_frame(VKContext &context) {
    VKState &state = context.state;
    if (state.features.enable_memory_mapping) {
        FrameDoneRequest request = { state.frame_timestamp };
        state.request_queue.push(request);

        state.surface_cache.clear_surfaces_changed(context.mem);
    }

    state.frame_timestamp++;
    state.current_frame_idx = state.frame_timestamp % MAX_FRAMES_RENDERING;

    vk::Device device = state.device;
    FrameObject &frame = state.frame();

    // wait on all fences still present to make sure
    if (!frame.rendered_fences.empty()) {
        // wait for the fences, then reset them

        if (state.features.enable_memory_mapping) {
            // this will underflow for the first MAX_FRAMES_RENDERING frames
            // but that's not an issue as frame.rendered_fences will be empty
            uint64_t previous_frame_timestamp = state.frame_timestamp - MAX_FRAMES_RENDERING;

            // the wait is done by the wait thread
            std::unique_lock<std::mutex> lock(state.new_frame_mutex);
            state.new_frame_condv.wait(lock, [&]() {
                return state.last_frame_waited >= previous_frame_timestamp;
            });
        }

        // The wait thread also completes mapped-memory synchronization, but verify these fences
        // directly before resetting them so shutdown cannot leave one in flight.
        auto result = context.state.wait_for_fences(frame.rendered_fences, std::numeric_limits<uint64_t>::max());
        if (result != vk::Result::eSuccess) {
            LOG_ERROR("Could not wait for fences.");
            assert(false);
            return;
        }

        // these submissions are done: release their ring data before their fences get reset and reused
        // (every context, they share the fences of the frame)
        for (VKContext *other : state.contexts)
            other->release_completed_submissions(frame.rendered_fences);

        // reset the fences in both case (the wait thread does not do that as they can still be used)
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

    context.last_vert_texture_count = ~0;
    context.last_frag_texture_count = ~0;

    frame.frame_timestamp = state.frame_timestamp;
}

void signal_sync_object(VKState &state, SceGxmSyncObject *sync_object, uint32_t timestamp) {
    assert(state.features.enable_memory_mapping);

    SyncSignalRequest request{
        .sync = sync_object,
        .timestamp = timestamp
    };
    state.request_queue.push(request);
}

} // namespace renderer::vulkan

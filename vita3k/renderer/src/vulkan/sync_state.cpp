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

#include <gxm/functions.h>
#include <renderer/functions.h>

#include <util/log.h>

namespace renderer::vulkan {

void sync_clipping(VKContext &context) {
    const auto [x, y, width, height] = context.record.region_clip;
    context.scissor = vk::Rect2D{ { x, y }, { static_cast<uint32_t>(width), static_cast<uint32_t>(height) } };
    if (!context.is_recording)
        return;

    context.render_cmd.setScissor(0, context.scissor);
    context.scissor_set = context.scissor;
}

void sync_stencil_func(VKContext &context, const bool is_back) {
    if (!context.is_recording)
        return;

    vk::StencilFaceFlags face;
    GxmStencilStateValues *state;
    if (context.record.two_sided == SCE_GXM_TWO_SIDED_DISABLED) {
        // the back state is not used when two sided is disabled
        if (is_back)
            return;

        face = vk::StencilFaceFlagBits::eFrontAndBack;
        state = &context.record.front_stencil_state_values;
    } else {
        face = is_back ? vk::StencilFaceFlagBits::eBack : vk::StencilFaceFlagBits::eFront;
        state = is_back ? &context.record.back_stencil_state_values : &context.record.front_stencil_state_values;
    }

    context.render_cmd.setStencilCompareMask(face, state->compare_mask);
    context.render_cmd.setStencilReference(face, state->ref);
    context.render_cmd.setStencilWriteMask(face, state->write_mask);
}

void sync_depth_bias(VKContext &context) {
    if (!context.is_recording)
        return;

    // The slope factor applies per raster pixel
    context.render_cmd.setDepthBias(static_cast<float>(context.record.depth_bias_unit), 0.0, static_cast<float>(context.record.depth_bias_slope) * context.state.res_multiplier);
}

// clears must stay inside the render area, which the framebuffer can make smaller than what the scene draws to
static vk::Rect2D framebuffer_rect(const VKContext &context) {
    const auto [width, height] = context.get_drawn_size();
    vk::Extent2D extent{ context.state.scale_size(width), context.state.scale_size(height) };
    if (context.current_framebuffer_extent.width) {
        extent.width = std::min(extent.width, context.current_framebuffer_extent.width);
        extent.height = std::min(extent.height, context.current_framebuffer_extent.height);
    }
    return { { 0, 0 }, extent };
}

void sync_depth_data(VKContext &context) {
    if (context.record.depth_stencil_surface.force_load)
        return;

    vk::ClearDepthStencilValue clear_value{
        .depth = context.record.depth_stencil_surface.background_depth
    };
    vk::ClearAttachment clear_attachment{
        .aspectMask = vk::ImageAspectFlagBits::eDepth,
        .clearValue = { .depthStencil = clear_value }
    };
    vk::ClearRect clear_rect{
        .rect = framebuffer_rect(context),
        .baseArrayLayer = 0,
        .layerCount = 1
    };
    context.render_cmd.clearAttachments(clear_attachment, clear_rect);
}

void sync_stencil_data(VKContext &context, const MemState &mem) {
    if (context.record.depth_stencil_surface.force_load)
        return;

    vk::ClearDepthStencilValue clear_value{
        .stencil = context.record.depth_stencil_surface.stencil
    };
    vk::ClearAttachment clear_attachment{
        .aspectMask = vk::ImageAspectFlagBits::eStencil,
        .clearValue = { .depthStencil = clear_value }
    };
    vk::ClearRect clear_rect{
        .rect = framebuffer_rect(context),
        .baseArrayLayer = 0,
        .layerCount = 1
    };
    context.render_cmd.clearAttachments(clear_attachment, clear_rect);
}

void sync_point_line_width(VKContext &context, const bool is_front) {
    if (!context.is_recording)
        return;

    if (is_front && context.state.physical_device_features.wideLines)
        context.render_cmd.setLineWidth(context.record.line_width * context.state.res_multiplier);
}

void sync_viewport(VKContext &context) {
    const auto [x_offset, y_offset, x_scale, y_scale] = context.record.viewport_xy;
    // Vulkan has no viewports without a width, which a new deferred context has. Its draws get an empty scissor.
    const float w = x_scale == 0.0f ? 1.0f : std::abs(2 * x_scale);
    const float h = 2 * y_scale;
    const float x = x_offset - std::abs(x_scale);
    const float y = y_offset - y_scale;

    const float res_multiplier = context.state.res_multiplier;

    // https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkViewport.html
    // https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#vertexpostproc-viewport
    // on gxm: x_f = xOffset + xScale * (x / w)
    // on vulkan: x_f = (x + width/2) + width/2 * (x / w)
    // the depth viewport is applied directly in the shader
    context.viewport = vk::Viewport{
        .x = x * res_multiplier,
        .y = y * res_multiplier,
        .width = w * res_multiplier,
        .height = h * res_multiplier,
        .minDepth = 0.0f,
        .maxDepth = 1.0f
    };

    if (!context.is_recording)
        return;
    context.render_cmd.setViewport(0, context.viewport);
    context.viewport_growth = 1.0f;
}

void refresh_pipeline(VKContext &context) {
    context.refresh_pipeline = true;
}

} // namespace renderer::vulkan

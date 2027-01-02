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

#include <gxm/types.h>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>

#include <gxm/functions.h>
#include <renderer/functions.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <bit>
#include <cmath>

namespace renderer {

static void layout_ssbo_offset_from_uniform_buffer_sizes(UniformBufferSizes &sizes, UniformBufferSizes &offsets, std::size_t &total_hold) {
    std::uint32_t last_offset = 0;

    for (std::size_t i = 0; i < sizes.size(); i++) {
        if (sizes[i] != 0) {
            // Round to vec4 unit
            offsets[i] = last_offset;
            last_offset += align(sizes[i], 4);
        } else {
            offsets[i] = static_cast<std::uint32_t>(-1);
        }
    }

    total_hold = static_cast<std::size_t>(last_offset);
}

COMMAND(handle_create_context) {
    TRACY_FUNC_COMMANDS(handle_create_context);
    std::unique_ptr<Context> *ctx = helper.pop<std::unique_ptr<Context> *>();
    bool result = false;

    switch (renderer.current_backend) {
    case Backend::OpenGL: {
        result = gl::create(*ctx);
        break;
    }

    case Backend::Vulkan: {
        result = vulkan::create(dynamic_cast<vulkan::VKState &>(renderer), *ctx, mem);
        break;
    }

    default: {
        REPORT_MISSING(renderer.current_backend);
        break;
    }
    }

    renderer.context = ctx->get();

    // fill with default values
    renderer.context->shader_hints = {
        .attributes = nullptr,
        .color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR
    };
    std::fill_n(renderer.context->shader_hints.vertex_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::fill_n(renderer.context->shader_hints.fragment_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);

    complete_command(renderer, helper, result);
}

COMMAND(handle_destroy_context) {
    TRACY_FUNC_COMMANDS(handle_destroy_context);
    std::unique_ptr<Context> *ctx = helper.pop<std::unique_ptr<Context> *>();

    // Queued notifications can still write to the slot of the context, which another one can get after this
    renderer.completions.finish();
    if (renderer.context == ctx->get())
        renderer.context = nullptr;
    if (renderer.current_backend == Backend::OpenGL) {
        auto &gl_state = dynamic_cast<gl::GLState &>(renderer);
        if (gl_state.last_scene_context == ctx->get())
            gl_state.last_scene_context = nullptr;
    }
    ctx->reset();

    complete_command(renderer, helper, 0);
}

COMMAND(handle_create_render_target) {
    TRACY_FUNC_COMMANDS(handle_create_render_target);
    std::unique_ptr<RenderTarget> *render_target = helper.pop<std::unique_ptr<RenderTarget> *>();
    SceGxmRenderTargetParams *params = helper.pop<SceGxmRenderTargetParams *>();

    bool result = false;

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        result = gl::create(dynamic_cast<gl::GLState &>(renderer), *render_target, *params, features);
        break;

    case Backend::Vulkan:
        result = vulkan::create(dynamic_cast<vulkan::VKState &>(renderer), *render_target, *params, features);
        break;

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
    (*render_target)->multisample_mode = params->multisampleMode;
    (*render_target)->guest_width = params->width;
    (*render_target)->guest_height = params->height;
    (*render_target)->has_macroblock_sync = (params->flags & SCE_GXM_RENDER_TARGET_MACROTILE_SYNC);
    if ((*render_target)->has_macroblock_sync) {
        // there are between 1 and 4 macroblocks in the x and y direction
        uint16_t nb_macroblocks_x = (params->flags >> 8) & 0b111;
        uint16_t nb_macroblocks_y = (params->flags >> 12) & 0b111;

        // the width and height should be multiple of 128
        (*render_target)->macroblock_width = static_cast<uint16_t>((params->width / nb_macroblocks_x) * renderer.res_multiplier);
        (*render_target)->macroblock_height = static_cast<uint16_t>((params->height / nb_macroblocks_y) * renderer.res_multiplier);
    }

    complete_command(renderer, helper, result);
}

COMMAND(handle_destroy_render_target) {
    TRACY_FUNC_COMMANDS(handle_destroy_render_target);
    std::unique_ptr<RenderTarget> *render_target = helper.pop<std::unique_ptr<RenderTarget> *>();

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        break;

    case Backend::Vulkan:
        vulkan::destroy(dynamic_cast<vulkan::VKState &>(renderer), *render_target);
        break;

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }

    render_target->reset();

    complete_command(renderer, helper, 0);
}

COMMAND(handle_memory_map) {
    TRACY_FUNC_COMMANDS(handle_memory_map);
    const Ptr<void> addr = helper.pop<Ptr<void>>();
    const uint32_t size = helper.pop<uint32_t>();

    if (renderer.current_backend == Backend::Vulkan) {
        dynamic_cast<vulkan::VKState &>(renderer).map_memory(mem, addr, size);
    }

    complete_command(renderer, helper, 0);
}

COMMAND(handle_memory_unmap) {
    TRACY_FUNC_COMMANDS(handle_memory_unmap);

    const Ptr<void> addr = helper.pop<Ptr<void>>();

    // the queued work may use the mapping
    renderer.completions.finish();
    if (renderer.current_backend == Backend::Vulkan) {
        dynamic_cast<vulkan::VKState &>(renderer).unmap_memory(mem, addr);
    }

    complete_command(renderer, helper, 0);
}

// whether blend has the factor the host has not
static bool has_dst_alpha_saturate(const SceGxmBlendInfo &blend) {
    const auto is_dst_alpha_saturate = [](SceGxmBlendFactor factor) {
        return factor == SCE_GXM_BLEND_FACTOR_DST_ALPHA_SATURATE;
    };
    return (blend.colorFunc != SCE_GXM_BLEND_FUNC_NONE && (is_dst_alpha_saturate(blend.colorSrc) || is_dst_alpha_saturate(blend.colorDst)))
        || (blend.alphaFunc != SCE_GXM_BLEND_FUNC_NONE && (is_dst_alpha_saturate(blend.alphaSrc) || is_dst_alpha_saturate(blend.alphaDst)));
}

uint32_t get_shader_blend(const State &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend) {
    // A Vita takes min(Ad, 1 - As) for the destination alpha saturate factor, which host blending
    // has not, and rounds what it blends to the nearest 8 bit value, which host blending does only
    // for factors of 0 and 1 (the blend unit of a host GPU takes shortcuts): the shader blends
    // reading the surface. Only the draws using such factors pay for it, the second case only in
    // high accuracy.
    if (!blend || program.is_native_color() || !state.features.is_programmable_blending_supported())
        return 0;

    const auto is_fractional = [](SceGxmBlendFactor factor) {
        return factor != SCE_GXM_BLEND_FACTOR_ZERO && factor != SCE_GXM_BLEND_FACTOR_ONE;
    };
    const bool rounds = state.features.emulate_vita_precision
        && ((blend->colorFunc != SCE_GXM_BLEND_FUNC_NONE && (is_fractional(blend->colorSrc) || is_fractional(blend->colorDst)))
            || (blend->alphaFunc != SCE_GXM_BLEND_FUNC_NONE && (is_fractional(blend->alphaSrc) || is_fractional(blend->alphaDst))));
    if (!has_dst_alpha_saturate(*blend) && !rounds)
        return 0;

    return std::bit_cast<uint32_t>(*blend);
}

// Client
bool create(std::unique_ptr<FragmentProgram> &fp, State &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend, GXPPtrMap &gxp_ptr_map) {
    switch (state.current_backend) {
    case Backend::OpenGL:
        gl::create(fp, dynamic_cast<gl::GLState &>(state), program, blend);
        break;

    case Backend::Vulkan:
        vulkan::create(fp, dynamic_cast<vulkan::VKState &>(state), program, blend);
        break;

    default:
        REPORT_MISSING(state.current_backend);
        return false;
    }

    // Try to hash this shader
    fp->hash = sha256(&program, program.size);
    gxp_ptr_map.emplace(fp->hash, &program);

    fp->buffer_count = shader::usse::get_uniform_buffer_sizes(program, fp->uniform_buffer_sizes);
    layout_ssbo_offset_from_uniform_buffer_sizes(fp->uniform_buffer_sizes, fp->uniform_buffer_data_offsets, fp->max_total_uniform_buffer_storage);
    fp->textures_used = gxp::get_textures_used(program);
    fp->texture_count = std::bit_width(fp->textures_used.to_ulong());
    fp->vita_iterator_locations = shader::get_vita_iterator_locations(program);
    fp->input_locations = shader::get_fragment_input_locations(program);

    return true;
}

bool uses_vita_iterators(const State &state, const FragmentProgram &fragment_program, SceGxmPrimitiveType type, SceGxmPolygonMode polygon_mode, bool maskupdate) {
    const bool triangles = type == SCE_GXM_PRIMITIVE_TRIANGLES || type == SCE_GXM_PRIMITIVE_TRIANGLE_STRIP
        || type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN || type == SCE_GXM_PRIMITIVE_TRIANGLE_EDGES;
    // the corners of triangles drawn as points take the values of the triangle at their pixels, like its inside. The
    // other point modes are sprites
    const bool points = polygon_mode == SCE_GXM_POLYGON_MODE_POINT_10UV || polygon_mode == SCE_GXM_POLYGON_MODE_POINT
        || polygon_mode == SCE_GXM_POLYGON_MODE_POINT_01UV;
    // on Vulkan the geometry shader has to pass on the size of the points
    const bool corners_as_points = polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT && state.current_backend == Backend::Vulkan && !state.features.support_geometry_point_size;
    return state.features.emulate_vita_precision && state.features.support_vita_iterators && triangles && !points && !corners_as_points && !maskupdate
        && !fragment_program.vita_iterator_locations.empty();
}

bool uses_vita_depth(const State &state, const SceGxmProgram &fragment_program, SceGxmPrimitiveType type, SceGxmPolygonMode polygon_mode, bool maskupdate) {
    const bool triangles = type == SCE_GXM_PRIMITIVE_TRIANGLES || type == SCE_GXM_PRIMITIVE_TRIANGLE_STRIP
        || type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN || type == SCE_GXM_PRIMITIVE_TRIANGLE_EDGES;
    return state.features.emulate_vita_depth && triangles && polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_FILL && !maskupdate
        && !fragment_program.is_depth_replace_used();
}

bool uses_vita_lines(const State &state, const GxmRecordState &record, SceGxmPrimitiveType type, bool maskupdate, bool reads_surface) {
    if (!state.features.emulate_vita_precision || !state.features.support_vita_iterators || type != SCE_GXM_PRIMITIVE_LINES || maskupdate)
        return false;

    // With shader interlock, a shader that reads the surface has the depth and stencil tests before it runs: the
    // padding of the quad covering a line, which the shader discards, would still write them. A line takes the state
    // of the front. The write mask of the stencil is not looked at: the Vulkan pipeline, which has the geometry
    // shader or not, is not keyed on it.
    if (reads_surface && state.features.should_use_shader_interlock()) {
        const GxmStencilStateOp &stencil = record.front_stencil_state_op;
        if (record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED || stencil.stencil_fail != SCE_GXM_STENCIL_OP_KEEP
            || stencil.depth_fail != SCE_GXM_STENCIL_OP_KEEP || stencil.depth_pass != SCE_GXM_STENCIL_OP_KEEP)
            return false;
    }
    return true;
}

float get_host_guard_band(const GxmRecordState &record, const RenderTarget &target, bool lines, float units_per_pixel, float scale, const HostViewportLimits &limits) {
    if (record.viewport_flat)
        return 1.0f;

    // in pixels: half the width of the line and the padding of its quad, or the pixel a host may cut
    const float reach = lines ? static_cast<float>(record.line_width) + 4.0f : 1.0f;
    float guard_band = HOST_GUARD_BAND;
    const float smaller = std::min(std::abs(record.viewport_xy[2]), std::abs(record.viewport_xy[3])) / units_per_pixel;
    const bool measured = target.guest_width == 960 && target.guest_height == 544;
    // a viewport of less than a pixel would be many times larger
    if (measured && smaller >= 1.0f)
        guard_band += reach / smaller;

    for (int axis = 0; axis < 2; axis++) {
        const float half = std::abs(record.viewport_xy[2 + axis]) * scale;
        const float center = record.viewport_xy[axis] * scale;
        // from the center to the closest limit
        const float room = std::min({ limits.max_size[axis] / 2.0f, limits.bounds[1] - center, center - limits.bounds[0] });
        if (half * guard_band > room)
            guard_band = std::max(room / half, 1.0f);
    }
    return guard_band;
}

bool get_guard_band_pixels(const GxmRecordState &record, float units_per_pixel, float scale, std::array<int32_t, 4> &pixels) {
    if (record.viewport_flat)
        return false;
    for (int axis = 0; axis < 2; axis++) {
        const float half = std::abs(record.viewport_xy[2 + axis]) * HOST_GUARD_BAND;
        for (int end = 0; end < 2; end++) {
            const float edge = record.viewport_xy[axis] + (end ? half : -half);
            const float snapped = std::floor(edge / units_per_pixel * 16.0f + 0.5f) / 16.0f * units_per_pixel;
            const float first = std::ceil(snapped * scale - 0.5f);
            if (std::isnan(first))
                return false;
            pixels[axis + 2 * end] = static_cast<int32_t>(std::clamp(first, -1048576.0f, 1048576.0f));
        }
    }
    return true;
}

uint32_t get_draw_shader_blend(const State &state, const GxmRecordState &record, const FragmentProgram &fragment_program, const SceGxmProgram &program, SceGxmPrimitiveType type, bool maskupdate) {
    const uint32_t shader_blend = fragment_program.shader_blend;
    // the host can only take over where the blending is all that reads the surface, and has the factors
    if (shader_blend == 0 || program.is_frag_color_used() || has_dst_alpha_saturate(std::bit_cast<SceGxmBlendInfo>(shader_blend)))
        return shader_blend;

    // the lines that reading the surface leaves to the host
    if (uses_vita_lines(state, record, type, maskupdate, true) || !uses_vita_lines(state, record, type, maskupdate, false))
        return shader_blend;
    return 0;
}

bool create(std::unique_ptr<VertexProgram> &vp, State &state, const SceGxmProgram &program, GXPPtrMap &gxp_ptr_map, const std::vector<SceGxmVertexAttribute> &attributes) {
    switch (state.current_backend) {
    case Backend::OpenGL:
        gl::create(vp, dynamic_cast<gl::GLState &>(state), program);
        break;

    case Backend::Vulkan:
        vulkan::create(vp, dynamic_cast<vulkan::VKState &>(state), program);
        break;

    default:
        REPORT_MISSING(state.current_backend);
        return false;
    }

    // Hash this shader
    vp->hash = sha256(&program, program.size);
    gxp_ptr_map.emplace(vp->hash, &program);

    vp->buffer_count = shader::usse::get_uniform_buffer_sizes(program, vp->uniform_buffer_sizes);
    shader::usse::get_attribute_informations(program, vp->attribute_infos);
    layout_ssbo_offset_from_uniform_buffer_sizes(vp->uniform_buffer_sizes, vp->uniform_buffer_data_offsets, vp->max_total_uniform_buffer_storage);
    vp->textures_used = gxp::get_textures_used(program);
    vp->texture_count = std::bit_width(vp->textures_used.to_ulong());

    if (vp->attribute_infos.empty()) {
        // Insert some symbols here
        if (program.primary_reg_count != 0) {
            for (size_t i = 0; i < attributes.size(); i++) {
                vp->attribute_infos.emplace(attributes[i].regIndex, shader::usse::AttributeInformation(static_cast<uint16_t>(i), SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
            }
        }
    }

    return true;
}

void create(SceGxmSyncObject *sync, State &state) {
    // Set as if the last display was already done
    sync->last_display = 0;
    sync->timestamp_current = 0;
    sync->timestamp_ahead = 0;
    sync->being_deleted = false;
}

void destroy_sync_object(State &state, std::function<void()> &&free) {
    Command *cmd = make_command(generic_command_allocate, generic_command_free, CommandOpcode::DestroySyncObject, nullptr, new std::function<void()>(std::move(free)));
    if (!state.command_buffer_queue.push_unbounded({ cmd, cmd, nullptr })) {
        // The renderer has stopped, the object goes with the memory of the app
        destroy_command_payload(*cmd);
        generic_command_free(cmd);
    }
}

bool init(FrameHost &frame, std::unique_ptr<State> &state, Backend backend, const Config &config, const Root &root_paths) {
    switch (backend) {
    case Backend::OpenGL:
        state = std::make_unique<gl::GLState>();
        state->frame = &frame;
        state->init_paths(root_paths);
        state->sys_lang = config.current_config.sys_lang;
        if (!gl::create(state, config))
            return false;
        break;

    case Backend::Vulkan:
        state = std::make_unique<vulkan::VKState>(config.current_config.gpu_idx);
        state->frame = &frame;
        state->init_paths(root_paths);
        state->sys_lang = config.current_config.sys_lang;
        if (!vulkan::create(state, config))
            return false;
        break;

    default:
        LOG_ERROR("Cannot create a renderer with unsupported backend {}.", static_cast<int>(backend));
        return false;
    }

    state->current_backend = backend;

    // Can change this
    state->command_buffer_queue.maxPendingCount_ = 30;

    return true;
}
} // namespace renderer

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

#include <renderer/functions.h>
#include <renderer/profile.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>
#include <renderer/gl/types.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <util/align.h>
#include <util/float_to_half.h>
#include <util/log.h>
#include <util/vector_utils.h>

#include <shader/spirv_recompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace renderer::gl {

static GLenum translate_depth_func(SceGxmDepthFunc depth_func) {
    R_PROFILE(__func__);

    switch (depth_func) {
    case SCE_GXM_DEPTH_FUNC_NEVER:
        return GL_NEVER;
    case SCE_GXM_DEPTH_FUNC_LESS:
        return GL_LESS;
    case SCE_GXM_DEPTH_FUNC_EQUAL:
        return GL_EQUAL;
    case SCE_GXM_DEPTH_FUNC_LESS_EQUAL:
        return GL_LEQUAL;
    case SCE_GXM_DEPTH_FUNC_GREATER:
        return GL_GREATER;
    case SCE_GXM_DEPTH_FUNC_NOT_EQUAL:
        return GL_NOTEQUAL;
    case SCE_GXM_DEPTH_FUNC_GREATER_EQUAL:
        return GL_GEQUAL;
    case SCE_GXM_DEPTH_FUNC_ALWAYS:
        return GL_ALWAYS;
    }

    return GL_ALWAYS;
}

static GLenum translate_stencil_op(SceGxmStencilOp stencil_op) {
    R_PROFILE(__func__);

    switch (stencil_op) {
    case SCE_GXM_STENCIL_OP_KEEP:
        return GL_KEEP;
    case SCE_GXM_STENCIL_OP_ZERO:
        return GL_ZERO;
    case SCE_GXM_STENCIL_OP_REPLACE:
        return GL_REPLACE;
    case SCE_GXM_STENCIL_OP_INCR:
        return GL_INCR;
    case SCE_GXM_STENCIL_OP_DECR:
        return GL_DECR;
    case SCE_GXM_STENCIL_OP_INVERT:
        return GL_INVERT;
    case SCE_GXM_STENCIL_OP_INCR_WRAP:
        return GL_INCR_WRAP;
    case SCE_GXM_STENCIL_OP_DECR_WRAP:
        return GL_DECR_WRAP;
    }

    return GL_KEEP;
}

static GLenum translate_stencil_func(SceGxmStencilFunc stencil_func) {
    R_PROFILE(__func__);

    switch (stencil_func) {
    case SCE_GXM_STENCIL_FUNC_NEVER:
        return GL_NEVER;
    case SCE_GXM_STENCIL_FUNC_LESS:
        return GL_LESS;
    case SCE_GXM_STENCIL_FUNC_EQUAL:
        return GL_EQUAL;
    case SCE_GXM_STENCIL_FUNC_LESS_EQUAL:
        return GL_LEQUAL;
    case SCE_GXM_STENCIL_FUNC_GREATER:
        return GL_GREATER;
    case SCE_GXM_STENCIL_FUNC_NOT_EQUAL:
        return GL_NOTEQUAL;
    case SCE_GXM_STENCIL_FUNC_GREATER_EQUAL:
        return GL_GEQUAL;
    case SCE_GXM_STENCIL_FUNC_ALWAYS:
        return GL_ALWAYS;
    }

    return GL_ALWAYS;
}

void sync_mask(const GLState &state, GLContext &context, const MemState &mem) {
    GLubyte initial_byte = context.record.depth_stencil_surface.mask ? 0xFF : 0;

#ifdef __ANDROID__
    auto width = context.render_target->width;
    auto height = context.render_target->height;
    std::vector<GLubyte> emptyData(width * height * 4, initial_byte);
    GLint texId;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texId);
    glBindTexture(GL_TEXTURE_2D, context.render_target->masktexture[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, &emptyData[0]);
    glBindTexture(GL_TEXTURE_2D, texId);
#else
    GLubyte clear_bytes[4] = { initial_byte, initial_byte, initial_byte, initial_byte };
    glClearTexImage(context.render_target->masktexture[0], 0, GL_RGBA, GL_UNSIGNED_BYTE, clear_bytes);
#endif
}

void sync_viewport_flat(const GLState &state, GLContext &context) {
    const GLsizei display_w = context.record.color_surface.width;
    const GLsizei display_h = context.record.color_surface.height;

    glViewport(0, static_cast<GLint>((context.current_framebuffer_height - display_h) * state.res_multiplier),
        static_cast<GLsizei>(display_w * state.res_multiplier), static_cast<GLsizei>(display_h * state.res_multiplier));
    glDepthRange(0, 1);
}

void sync_viewport_real(const GLState &state, GLContext &context, const float xOffset, const float yOffset, const float zOffset,
    const float xScale, const float yScale, const float zScale) {
    const GLfloat ymin = yOffset + yScale;
    const GLfloat ymax = yOffset - yScale - 1;

    const GLfloat w = std::abs(2 * xScale);
    const GLfloat h = std::abs(2 * yScale);
    const GLfloat x = xOffset - std::abs(xScale);
    const GLfloat y = std::min<GLfloat>(ymin, ymax);

    glViewport(x * state.res_multiplier, y * state.res_multiplier, w * state.res_multiplier, h * state.res_multiplier);
    glDepthRangef(0.0f, 1.0f);
}

void sync_clipping(const GLState &state, GLContext &context) {
    const GLsizei display_h = context.current_framebuffer_height;
    const GLsizei scissor_x = context.record.region_clip_min.x;
    GLsizei scissor_y = 0;

    if (context.record.viewport_flip[1] == -1.0f)
        scissor_y = context.record.region_clip_min.y;
    else
        scissor_y = display_h - context.record.region_clip_max.y - 1;

    const GLsizei scissor_w = context.record.region_clip_max.x - context.record.region_clip_min.x + 1;
    const GLsizei scissor_h = context.record.region_clip_max.y - context.record.region_clip_min.y + 1;

    switch (context.record.region_clip_mode) {
    case SCE_GXM_REGION_CLIP_NONE:
        glDisable(GL_SCISSOR_TEST);
        break;
    case SCE_GXM_REGION_CLIP_ALL:
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 0, 0);
        break;
    case SCE_GXM_REGION_CLIP_OUTSIDE:
        glEnable(GL_SCISSOR_TEST);
        glScissor(static_cast<GLint>(scissor_x * state.res_multiplier), static_cast<GLint>(scissor_y * state.res_multiplier),
            static_cast<GLsizei>(scissor_w * state.res_multiplier), static_cast<GLsizei>(scissor_h * state.res_multiplier));
        break;
    case SCE_GXM_REGION_CLIP_INSIDE:
        // TODO: Implement SCE_GXM_REGION_CLIP_INSIDE
        glDisable(GL_SCISSOR_TEST);
        LOG_WARN("Unimplemented region clip mode used: SCE_GXM_REGION_CLIP_INSIDE");
        break;
    }
}

void sync_cull(const GxmRecordState &state) {
    // Culling.
    switch (state.cull_mode) {
    case SCE_GXM_CULL_CCW:
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        break;
    case SCE_GXM_CULL_CW:
        glEnable(GL_CULL_FACE);
        glCullFace(GL_FRONT);
        break;
    case SCE_GXM_CULL_NONE:
        glDisable(GL_CULL_FACE);
        break;
    }
}

void sync_depth_func(const SceGxmDepthFunc func, const bool is_front) {
    if (is_front)
        glDepthFunc(translate_depth_func(func));
}

void sync_depth_write_enable(const SceGxmDepthWriteMode mode, const bool is_front) {
    if (is_front)
        glDepthMask(mode == SCE_GXM_DEPTH_WRITE_ENABLED ? GL_TRUE : GL_FALSE);
}

void sync_depth_data(const GLState &renderer, const renderer::GxmRecordState &state) {
    // Depth test.
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);

    if (!state.depth_stencil_surface.force_load) {
        if (renderer.surface_cache.support_unclamped_depth && state.depth_stencil_surface.depth_data.address()
            && is_float_depth_format(state.depth_stencil_surface.get_format()))
            renderer.clear_depth_unclamped(state.depth_stencil_surface.background_depth);
        else
            glClearDepthf(state.depth_stencil_surface.background_depth);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
}

void sync_stencil_func(const GxmRecordState &state, const bool is_back_stencil) {
    GLenum face;
    if (state.two_sided == SCE_GXM_TWO_SIDED_DISABLED) {
        // the back state is not used when two sided is disabled
        if (is_back_stencil)
            return;
        face = GL_FRONT_AND_BACK;
    } else {
        // the y flip makes the GXM front faces back faces for OpenGL, as for culling
        face = is_back_stencil ? GL_FRONT : GL_BACK;
    }
    const GxmStencilStateOp &state_op = is_back_stencil ? state.back_stencil_state_op : state.front_stencil_state_op;
    const GxmStencilStateValues &state_vals = is_back_stencil ? state.back_stencil_state_values : state.front_stencil_state_values;

    glStencilOpSeparate(face,
        translate_stencil_op(state_op.stencil_fail),
        translate_stencil_op(state_op.depth_fail),
        translate_stencil_op(state_op.depth_pass));
    glStencilFuncSeparate(face, translate_stencil_func(state_op.func), state_vals.ref, state_vals.compare_mask);
    glStencilMaskSeparate(face, state_vals.write_mask);
}

void sync_stencil_data(const GxmRecordState &state, const MemState &mem) {
    // Stencil test.
    glEnable(GL_STENCIL_TEST);
    glStencilMask(0xFF);
    if (!state.depth_stencil_surface.force_load) {
        glClearStencil(state.depth_stencil_surface.stencil);
        glClear(GL_STENCIL_BUFFER_BIT);
    }
}

void sync_depth_stencil_data(const GLState &renderer, const GxmRecordState &state) {
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);

    if (state.depth_stencil_surface.force_load)
        return;

    // clear both aspects with a single call, clearing them separately keeps the
    // driver from fast clearing the packed depth stencil buffer
    if (renderer.surface_cache.support_unclamped_depth && state.depth_stencil_surface.depth_data.address()
        && is_float_depth_format(state.depth_stencil_surface.get_format()))
        renderer.clear_depth_unclamped(state.depth_stencil_surface.background_depth);
    else
        glClearDepthf(state.depth_stencil_surface.background_depth);
    glClearStencil(state.depth_stencil_surface.stencil);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

void sync_polygon_mode(const SceGxmPolygonMode mode, const bool front) {
    // TODO: Why decap this?
    const GLint face = GL_FRONT_AND_BACK;

    // Polygon Mode.
    switch (mode) {
    case SCE_GXM_POLYGON_MODE_POINT_10UV:
    case SCE_GXM_POLYGON_MODE_POINT:
    case SCE_GXM_POLYGON_MODE_POINT_01UV:
    case SCE_GXM_POLYGON_MODE_TRIANGLE_POINT:
        glPolygonMode(face, GL_POINT);
        break;
    case SCE_GXM_POLYGON_MODE_LINE:
    case SCE_GXM_POLYGON_MODE_TRIANGLE_LINE:
        glPolygonMode(face, GL_LINE);
        break;
    case SCE_GXM_POLYGON_MODE_TRIANGLE_FILL:
        glPolygonMode(face, GL_FILL);
        break;
    }
}

void sync_point_line_width(const GLState &state, const std::uint32_t width, const bool is_front) {
    // Point Line Width
    if (is_front) {
        glLineWidth(width * state.res_multiplier);
        glPointSize(width * state.res_multiplier);
    }
}

void sync_depth_bias(const int factor, const int unit, const bool is_front) {
    // Depth Bias
    if (is_front) {
        // The offset only applies to the polygon modes it is enabled for
        glEnable(GL_POLYGON_OFFSET_FILL);
#ifndef __ANDROID__
        glEnable(GL_POLYGON_OFFSET_LINE);
        glEnable(GL_POLYGON_OFFSET_POINT);
#endif
        glPolygonOffset(static_cast<GLfloat>(factor), static_cast<GLfloat>(unit));
    }
}

void sync_texture(GLState &state, GLContext &context, MemState &mem, std::size_t index, SceGxmTexture texture,
    const Config &config) {
    Address data_addr = texture.data_addr << 2;

    if (!is_valid_addr(mem, data_addr)) {
        LOG_WARN("Texture has freed data.");
        return;
    }

    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    if (gxm::is_paletted_format(base_format) && texture.palette_addr == 0) {
        LOG_WARN("Ignoring null palette texture");
        return;
    }

    if (index >= SCE_GXM_MAX_TEXTURE_UNITS) {
        // Vertex textures
        context.shader_hints.vertex_textures[index - SCE_GXM_MAX_TEXTURE_UNITS] = format;
    } else {
        context.shader_hints.fragment_textures[index] = format;
    }

    glActiveTexture(static_cast<GLenum>(static_cast<std::size_t>(GL_TEXTURE0) + index));
    state.surface_cache.set_gamma_sampling(index, 0);

    // linear strided textures use the mag filter as the min filter too
    const bool point_sampled = (texture.mag_filter == SCE_GXM_TEXTURE_FILTER_POINT)
        && ((texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) || (texture.min_filter == SCE_GXM_TEXTURE_FILTER_POINT));

    std::uint64_t texture_as_surface = 0;
    const GLint *swizzle_surface = nullptr;
    bool only_nearest = false;
    bool filterable_surface = false;

    // A texture covering only the top left part of the surface being rendered (the first tile of an atlas, for example)
    // must be cropped out of it like the other parts: binding the whole attachment would squeeze the surface into it
    const SceGxmColorSurface &target = context.record.color_surface;
    const std::uint32_t texture_width = gxm::get_width(texture);
    const std::uint32_t texture_height = gxm::get_height(texture);
    const bool covers_part_of_target = texture_width <= target.width && texture_height <= target.height
        && (texture_width < target.width || texture_height < target.height);

    if (target.data.address() == data_addr && !covers_part_of_target) {
        texture_as_surface = context.current_color_attachment;
        swizzle_surface = color::translate_swizzle(context.record.color_surface.colorFormat);

        const SceGxmColorBaseFormat surface_format = gxm::get_base_format(context.record.color_surface.colorFormat);
        const bool stored_rawly = state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(surface_format);
        filterable_surface = !stored_rawly && !color::is_write_surface_non_linearity_filtering(surface_format);
        if (index < SCE_GXM_MAX_TEXTURE_UNITS) {
            const uint32_t bit = 1U << index;
            if (filterable_surface && !point_sampled && (state.res_multiplier > 1.0f))
                context.self_sampling_mipmap_units |= bit;
            else
                context.self_sampling_mipmap_units &= ~bit;
        }

        vector_utils::push_if_not_exists(context.self_sampling_indices, index);
    } else {
        vector_utils::erase_first(context.self_sampling_indices, index);
        if (index < SCE_GXM_MAX_TEXTURE_UNITS)
            context.self_sampling_mipmap_units &= ~(1U << index);

        SceGxmColorBaseFormat format_target_of_texture;

        std::uint16_t width = static_cast<std::uint16_t>(gxm::get_width(texture));
        std::uint16_t height = static_cast<std::uint16_t>(gxm::get_height(texture));

        if (renderer::texture::convert_base_texture_format_to_base_color_format(base_format, format_target_of_texture)) {
            std::uint32_t stride_in_pixels = width;

            switch (texture.texture_type()) {
            case SCE_GXM_TEXTURE_LINEAR_STRIDED:
                stride_in_pixels = gxm::get_stride_in_bytes(texture) / ((gxm::bits_per_pixel(base_format) + 7) >> 3);
                break;
            case SCE_GXM_TEXTURE_LINEAR:
                // when the texture is linear, the stride should be aligned to 8 pixels
                stride_in_pixels = align(stride_in_pixels, 8);
                break;
            case SCE_GXM_TEXTURE_TILED:
                // tiles are 32x32
                stride_in_pixels = align(stride_in_pixels, 32);
                break;
            default:
                break;
            }

            std::uint32_t swizz_raw = 0;

            texture_as_surface = state.surface_cache.retrieve_color_surface_texture_handle(
                state, width, height, stride_in_pixels, format_target_of_texture, Ptr<void>(data_addr),
                SurfaceTextureRetrievePurpose::SAMPLING, swizz_raw, nullptr, nullptr, texture.gamma_mode != 0);

            swizzle_surface = color::translate_swizzle(static_cast<SceGxmColorFormat>(format_target_of_texture | swizz_raw));
            only_nearest = color::is_write_surface_non_linearity_filtering(format_target_of_texture);
            filterable_surface = (texture_as_surface != 0) && !only_nearest;

            if (texture_as_surface && texture.gamma_mode) {
                const GLuint surface = static_cast<GLuint>(texture_as_surface);
                texture_as_surface = state.surface_cache.retrieve_srgb_copy(surface);
                if (texture_as_surface == surface)
                    // stored as sRGB: if a later draw stores it as RGBA8, the unit must still decode
                    state.surface_cache.set_gamma_sampling(index, surface);
                else if (filterable_surface && (state.res_multiplier > 1.0f))
                    generate_surface_mipmaps(static_cast<GLuint>(texture_as_surface), state.res_multiplier);
            }
        }

        // Try to retrieve S24D8 texture
        if (!texture_as_surface) {
            SceGxmDepthStencilSurface lookup_temp;
            lookup_temp.depth_data = data_addr;
            lookup_temp.stencil_data.reset();

            texture_as_surface = state.surface_cache.retrieve_depth_stencil_texture_handle(state, mem, lookup_temp, width, height, true);
            if (texture_as_surface) {
                only_nearest = true;
            }
        }
    }

    if (index < SCE_GXM_MAX_TEXTURE_UNITS) {
        const uint32_t bit = 1U << index;
        if (filterable_surface && !point_sampled && (state.res_multiplier > 1.0f))
            context.current_frag_render_info.surface_mask |= bit;
        else
            context.current_frag_render_info.surface_mask &= ~bit;
    }

    // point-sampled reads of a mipmapped surface stay on the base level, as before mipmaps were added
    GLuint sampler = 0;
    if (filterable_surface && point_sampled && (state.res_multiplier > 1.0f)) {
        if (!context.point_surface_samplers[0]) {
            context.point_surface_samplers.init(glGenSamplers, glDeleteSamplers);
            for (int decode = 0; decode < 2; decode++) {
                const GLuint point_sampler = context.point_surface_samplers[decode];
                glSamplerParameteri(point_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glSamplerParameteri(point_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                if (state.surface_cache.support_srgb_decode)
                    glSamplerParameteri(point_sampler, GL_TEXTURE_SRGB_DECODE_EXT, decode ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);
            }
        }
        sampler = context.point_surface_samplers[texture.gamma_mode ? 1 : 0];
    }
    glBindSampler(static_cast<GLuint>(index), sampler);

    if (texture_as_surface != 0) {
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture_as_surface));
        if (state.surface_cache.support_srgb_decode)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SRGB_DECODE_EXT, texture.gamma_mode ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);

        if (only_nearest) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }

        if (base_format != SCE_GXM_TEXTURE_BASE_FORMAT_X8U24) {
            // a surface keeps the components apart, unlike the packed upload of a U4U4U4U4 texture
            const SceGxmTextureFormat swizzle_format = (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4)
                ? static_cast<SceGxmTextureFormat>(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 | (format & SCE_GXM_TEXTURE_SWIZZLE_MASK))
                : format;
            const GLint *swizzle = texture::translate_swizzle(swizzle_format);

            if (swizzle) {
                if (swizzle_surface) {
                    if (std::memcmp(swizzle_surface, swizzle, 16) != 0) {
                        // Surface is stored in RGBA in GPU memory, unless in other circumstances. So we must reverse order
                        for (int i = 0; i < 4; i++) {
                            if ((swizzle[i] < GL_RED) || (swizzle[i] > GL_ALPHA)) {
                                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R + i, swizzle[i]);
                            } else {
                                for (int j = 0; j < 4; j++) {
                                    if (swizzle[i] == swizzle_surface[j]) {
                                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R + i, GL_RED + j);
                                        break;
                                    }
                                }
                            }
                        }
                    } else {
                        const GLint default_rgba[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
#ifdef __ANDROID__
                        for (int i = 0; i < 4; i++) {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R + i, default_rgba[i]);
                        }
#else
                        glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, default_rgba);
#endif
                    }
                } else {
                    static bool has_happened = false;
                    LOG_TRACE_IF(!has_happened, "No surface swizzle found, use default texture swizzle");
                    has_happened = true;
#ifdef __ANDROID__
                    for (int i = 0; i < 4; i++) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R + i, swizzle[i]);
                    }
#else
                    glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
#endif
                }
            }
        }
    } else {
        state.complete_readbacks_overlapping(mem, data_addr, data_addr + renderer::texture::texture_source_size(texture));
        if (config.texture_cache) {
            state.texture_cache.cache_and_bind_texture(texture, mem);
        } else {
            texture::bind_texture_without_cache(state.texture_cache, texture, mem);
        }
    }

    glActiveTexture(GL_TEXTURE0);
}

void sync_blending(const GxmRecordState &state, const FeatureState &features, const MemState &mem) {
    // Blending.
    const SceGxmFragmentProgram &gxm_fragment_program = *state.fragment_program.get(mem);
    const GLFragmentProgram &fragment_program = *reinterpret_cast<GLFragmentProgram *>(
        gxm_fragment_program.renderer_data.get());

    if (features.should_use_shader_interlock() && gxm_fragment_program.program.get(mem)->is_frag_color_used()) {
        // The shader stores the color through an image and has no output, what the color attachment would receive is undefined.
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        return;
    }

    glColorMask(fragment_program.color_mask_red, fragment_program.color_mask_green, fragment_program.color_mask_blue, fragment_program.color_mask_alpha);
    if (fragment_program.blend_enabled) {
        glEnable(GL_BLEND);
        glBlendEquationSeparate(fragment_program.color_func, fragment_program.alpha_func);
        glBlendFuncSeparate(fragment_program.color_src, fragment_program.color_dst, fragment_program.alpha_src, fragment_program.alpha_dst);
    } else {
        glDisable(GL_BLEND);
    }
}

void clear_previous_uniform_storage(GLContext &context) {
    context.vertex_uniform_buffer_storage_ptr.first = nullptr;
    context.vertex_uniform_buffer_storage_ptr.second = 0;
    context.fragment_uniform_buffer_storage_ptr.first = nullptr;
    context.fragment_uniform_buffer_storage_ptr.second = 0;
}

template <typename T>
static T read_component(const uint8_t *data, uint32_t index) {
    T value;
    std::memcpy(&value, data + index * sizeof(T), sizeof(T));
    return value;
}

// GL reads a stream with a stride of 0 as tightly packed, GXM repeats its first element instead
static void set_constant_vertex_attribute(GLuint location, GLenum type, uint32_t component_count, bool integral, bool normalized, const uint8_t *data) {
    component_count = std::min(component_count, 4u);

    if (type == GL_FLOAT || type == GL_HALF_FLOAT) {
        GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        for (uint32_t c = 0; c < component_count; c++)
            v[c] = (type == GL_FLOAT) ? read_component<float>(data, c) : util::decode_flt16(read_component<uint16_t>(data, c));
        glVertexAttrib4fv(location, v);
        return;
    }

    int64_t raw[4] = { 0, 0, 0, 1 };
    bool is_signed = false;
    uint32_t bits = 32;
    for (uint32_t c = 0; c < component_count; c++) {
        switch (type) {
        case GL_UNSIGNED_BYTE:
            raw[c] = read_component<uint8_t>(data, c);
            bits = 8;
            break;
        case GL_BYTE:
            raw[c] = read_component<int8_t>(data, c);
            is_signed = true;
            bits = 8;
            break;
        case GL_UNSIGNED_SHORT:
            raw[c] = read_component<uint16_t>(data, c);
            bits = 16;
            break;
        case GL_SHORT:
            raw[c] = read_component<int16_t>(data, c);
            is_signed = true;
            bits = 16;
            break;
        case GL_UNSIGNED_INT:
            raw[c] = read_component<uint32_t>(data, c);
            break;
        default:
            raw[c] = read_component<int32_t>(data, c);
            is_signed = true;
            break;
        }
    }

    if (integral) {
        if (is_signed) {
            const GLint v[4] = { static_cast<GLint>(raw[0]), static_cast<GLint>(raw[1]), static_cast<GLint>(raw[2]), static_cast<GLint>(raw[3]) };
            glVertexAttribI4iv(location, v);
        } else {
            const GLuint v[4] = { static_cast<GLuint>(raw[0]), static_cast<GLuint>(raw[1]), static_cast<GLuint>(raw[2]), static_cast<GLuint>(raw[3]) };
            glVertexAttribI4uiv(location, v);
        }
        return;
    }

    const double max_value = static_cast<double>((int64_t(1) << (is_signed ? bits - 1 : bits)) - 1);
    GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    for (uint32_t c = 0; c < component_count; c++)
        v[c] = normalized ? static_cast<GLfloat>(std::max(raw[c] / max_value, -1.0)) : static_cast<GLfloat>(raw[c]);
    glVertexAttrib4fv(location, v);
}

void sync_vertex_streams_and_attributes(GLContext &context, GxmRecordState &state, const MemState &mem) {
    // Vertex attributes.
    const SceGxmVertexProgram &vertex_program = *state.vertex_program.get(mem);
    GLVertexProgram *glvert = reinterpret_cast<GLVertexProgram *>(vertex_program.renderer_data.get());

    // Each draw will upload the stream data. Assuming that, we can just bind buffer, upload data
    // The GXM submit side should already submit used buffer, but we just delete all just in case
    // the ring buffer is mapped write-only, so the constant attributes are read from guest memory
    std::array<const std::uint8_t *, SCE_GXM_MAX_VERTEX_STREAMS> guest_data;
    std::array<std::size_t, SCE_GXM_MAX_VERTEX_STREAMS> offset_in_buffer;
    for (std::size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++) {
        guest_data[i] = nullptr;
        offset_in_buffer[i] = 0;
        if (state.vertex_streams[i].data) {
            const std::uint8_t *data = state.vertex_streams[i].data.get(mem);
            std::pair<std::uint8_t *, std::size_t> result = context.vertex_stream_ring_buffer.allocate(state.vertex_streams[i].size);
            if (!result.first) {
                LOG_ERROR("Failed to allocate vertex stream data from GPU!");
            } else {
                std::memcpy(result.first, data, state.vertex_streams[i].size);
                guest_data[i] = data;
                offset_in_buffer[i] = result.second;
            }

            state.vertex_streams[i].data = nullptr;
            state.vertex_streams[i].size = 0;
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, context.vertex_stream_ring_buffer.handle());

    for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
        if (!glvert->attribute_infos.contains(attribute.regIndex))
            continue;

        const SceGxmVertexStream &stream = vertex_program.streams[attribute.streamIndex];

        GLenum type = attribute_format_to_gl_type(attribute.format);
        const GLboolean normalized = attribute_format_normalized(attribute.format);

        bool upload_integral = false;

        shader::usse::AttributeInformation info = glvert->attribute_infos.at(attribute.regIndex);
        int attrib_location = info.location;

        // these 2 values are only used when a matrix is used as a vertex attribute
        // this is only supported for regformated attribute for now
        uint32_t array_size = 1;
        uint32_t array_element_size = 0;
        uint8_t component_count = attribute.componentCount;

        if (info.regformat) {
            component_count = info.component_count;
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8:
            case SCE_GXM_PARAMETER_TYPE_S8:
            case SCE_GXM_PARAMETER_TYPE_C10:
                type = GL_UNSIGNED_BYTE;
                break;
            case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16:
            case SCE_GXM_PARAMETER_TYPE_F16:
                type = GL_UNSIGNED_SHORT;
                break;
            default:
                // U32 format
                type = GL_UNSIGNED_INT;
                break;
            }
            upload_integral = true;

            if (info.gxm_type == SCE_GXM_PARAMETER_TYPE_C10)
                // this is 10-bit and not 8-bit
                component_count = (component_count * 10 + 7) / 8;

            if (component_count > 4) {
                // a matrix is used as an attribute, pack everything into an array of vec4
                array_size = (component_count + 3) / 4;
                array_element_size = 4 * gxm::attribute_format_size(attribute.format);
                component_count = 4;
            }
        } else {
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8:
            case SCE_GXM_PARAMETER_TYPE_S8:
            case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16:
            case SCE_GXM_PARAMETER_TYPE_U32:
            case SCE_GXM_PARAMETER_TYPE_S32:
                upload_integral = true;
                break;
            default:
                break;
            }
        }

        const std::uint16_t stream_index = attribute.streamIndex;

        for (uint32_t i = 0; i < array_size; i++) {
            const bool integral = upload_integral || (attribute.format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED);
            if (stream.stride > 0) {
                if (integral) {
                    glVertexAttribIPointer(attrib_location + i, component_count, type, stream.stride, reinterpret_cast<const GLvoid *>(i * array_element_size + attribute.offset + offset_in_buffer[stream_index]));
                } else {
                    glVertexAttribPointer(attrib_location + i, component_count, type, normalized, stream.stride, reinterpret_cast<const GLvoid *>(i * array_element_size + attribute.offset + offset_in_buffer[stream_index]));
                }
                glEnableVertexAttribArray(attrib_location + i);
            } else {
                glDisableVertexAttribArray(attrib_location + i);
                if (guest_data[stream_index])
                    set_constant_vertex_attribute(attrib_location + i, type, component_count, integral, normalized, guest_data[stream_index] + i * array_element_size + attribute.offset);
            }

            if (gxm::is_stream_instancing(static_cast<SceGxmIndexSource>(stream.indexSource))) {
                glVertexAttribDivisor(attrib_location + i, 1);
            } else {
                glVertexAttribDivisor(attrib_location + i, 0);
            }
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}
} // namespace renderer::gl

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

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>

#include <renderer/state.h>
#include <renderer/types.h>

#include <gxm/types.h>
#include <util/log.h>

#include <shader/spirv_recompiler.h>

#include <features/state.h>
#include <gxm/functions.h>

#include <spdlog/fmt/bin_to_hex.h>

#include <bit>
#include <cmath>

namespace renderer::gl {
static GLenum translate_primitive(SceGxmPrimitiveType primType) {
    R_PROFILE(__func__);

    switch (primType) {
    case SCE_GXM_PRIMITIVE_TRIANGLES:
        return GL_TRIANGLES;
    case SCE_GXM_PRIMITIVE_TRIANGLE_STRIP:
        return GL_TRIANGLE_STRIP;
    case SCE_GXM_PRIMITIVE_TRIANGLE_FAN:
        return GL_TRIANGLE_FAN;
    case SCE_GXM_PRIMITIVE_LINES:
        return GL_LINES;
    case SCE_GXM_PRIMITIVE_POINTS:
        return GL_POINTS;
    case SCE_GXM_PRIMITIVE_TRIANGLE_EDGES: // Todo: Implement this
        LOG_WARN("Unsupported primitive: SCE_GXM_PRIMITIVE_TRIANGLE_EDGES, using GL_TRIANGLES instead");
        return GL_TRIANGLES;
    }
    return GL_TRIANGLES;
}

// Data of a draw that is skipped must not leak into the next one, which would copy the stale streams
static void drop_draw_data(GLContext &context) {
    for (auto &stream : context.record.vertex_streams) {
        stream.data = nullptr;
        stream.size = 0;
    }
    clear_previous_uniform_storage(context);
}

static void recompile_fragment_shaders(GLState &renderer, GLContext &context) {
    renderer.update_shader_version();
    renderer.fragment_shader_cache.clear();
    renderer.program_cache.clear();
    // what is in flight was built without the test as well
    renderer.pending_programs.clear();
    renderer.worker_programs.clear();
    renderer.shader_sources[0].clear();
    renderer.shader_sources[1].clear();
    {
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);
        renderer.shader_translations.clear();
    }
    context.last_draw_fragment_program_hash = {};
}

void draw(GLState &renderer, GLContext &context, const FeatureState &features, SceGxmPrimitiveType type, SceGxmIndexFormat format, void *indices, size_t count, uint32_t instance_count,
    MemState &mem, const Config &config, int32_t base_vertex) {
    R_PROFILE(__func__);

    // a draw whose color nothing observes and which leaves depth, stencil and guest memory untouched has no effect,
    // unless its samples are counted for the visibility buffer
    const bool counts_visibility = !context.record.is_maskupdate && context.visibility_buffer && context.visibility_index >= 0;
    if (context.record.skip_color_output && !counts_visibility && !may_write_depth_stencil(context.record) && !may_store_to_memory(context.record, mem)) {
        drop_draw_data(context);
        return;
    }

    GLuint program_id = context.last_draw_program;

    const SceGxmFragmentProgram &gxm_fragment_program = *context.record.fragment_program.get(mem);
    const SceGxmProgram &fragment_program_gxp = *gxm_fragment_program.program.get(mem);
    // A surface drawn in a taller one kept from before has its draws without a viewport moved up by the difference
    // (see sync_viewport_flat): the pixels of the fragment shader are then not those of the surface, and the host
    // interpolates and draws the lines
    const bool surface_moved = context.record.viewport_flat && context.current_framebuffer_height != context.record.color_surface.height;
    // the shader of the program blends, or the host does for this draw
    const uint32_t shader_blend = surface_moved
        ? gxm_fragment_program.renderer_data->shader_blend
        : get_draw_shader_blend(renderer, context.record, *gxm_fragment_program.renderer_data, fragment_program_gxp, type, gxm_fragment_program.is_maskupdate);
    const bool host_blends = shader_blend != gxm_fragment_program.renderer_data->shader_blend;
    // the program reads the surface or the shader blends
    const bool reads_frag_color = fragment_program_gxp.is_frag_color_used() || shader_blend != 0;
    const SceGxmColorBaseFormat blend_color_format = gxm::get_base_format(context.record.color_surface.colorFormat);

    if (!renderer.features.use_mask_bit && gxm_fragment_program.is_maskupdate) {
        static bool has_happened = false;
        LOG_ERROR_IF(!has_happened, "Mask bit is disabled!");
        has_happened = true;
        return;
    }

    // a background mask of 0 rejects fragments before any mask update draw
    if (renderer.features.use_mask_bit && (gxm_fragment_program.is_maskupdate || !context.record.depth_stencil_surface.mask) && !renderer.mask_used) {
        LOG_INFO("The game uses the mask, recompiling shaders with the mask test");
        renderer.mask_used = true;
        recompile_fragment_shaders(renderer, context);
    }

    const bool front_disabled = context.record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED;
    const bool back_disabled = (context.record.two_sided == SCE_GXM_TWO_SIDED_DISABLED) ? front_disabled : context.record.back_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED;
    if (front_disabled != back_disabled && !renderer.side_disable_used) {
        LOG_INFO("The game disables the fragment program of one side, recompiling shaders to discard it");
        renderer.side_disable_used = true;
        recompile_fragment_shaders(renderer, context);
    }

    // Shader interlock uses early depth tests, which ignore gl_FragDepth writes.
    // Keep that path unchanged until depth replacement can preserve its ordering.
    // Known limitation: a shader that blends reads the surface too (see get_shader_blend), so with shader interlock
    // its draws lose the depth replacement the host blending kept.
    const bool early_depth = reads_frag_color && features.should_use_shader_interlock();
    // Polygon offset does not affect independent points or lines. Triangle
    // polygon modes still use it, including triangles rasterized as points/lines.
    const bool polygon_bias = renderer.depth_bias_active
        && type != SCE_GXM_PRIMITIVE_POINTS && type != SCE_GXM_PRIMITIVE_LINES;
    const bool unclamped_depth = renderer.surface_cache.support_unclamped_depth && context.record.viewport_flat
        && context.record.depth_stencil_surface.depth_data.address()
        && gxm::is_float_depth_format(context.record.depth_stencil_surface.get_format())
        && !gxm_fragment_program.is_maskupdate && !early_depth
        // gl_FragDepth replaces the rasterizer's depth, including polygon offset.
        && !polygon_bias;
    context.shader_hints.gl_depth_replacement = unclamped_depth;
    const bool vita_iterators = !surface_moved
        && uses_vita_iterators(renderer, *gxm_fragment_program.renderer_data, type, context.record.front_polygon_mode, gxm_fragment_program.is_maskupdate);
    context.shader_hints.vita_iterators = vita_iterators;
    const bool vita_lines = !surface_moved && uses_vita_lines(renderer, context.record, type, gxm_fragment_program.is_maskupdate, reads_frag_color);
    context.shader_hints.vita_lines = vita_lines;
    context.shader_hints.shader_blend = shader_blend;
    if (context.host_blends_draw != host_blends) {
        context.host_blends_draw = host_blends;
        sync_blending(context, context.record, features, mem);
    }

    renderer.apply_async_compilation();

    // Links already in flight are still polled after the setting is turned off
    if (renderer.defer_gl_status_checks || renderer.compile_worker || !renderer.pending_programs.empty())
        renderer.poll_pending_programs();

    const SceGxmVertexProgram &gxm_vertex_program = *context.record.vertex_program.get(mem);
    const auto &vert_hash = gxm_vertex_program.renderer_data->hash;
    const auto &frag_hash = gxm_fragment_program.renderer_data->hash;

    // Trying to cache: the last time vs this time shader pair. Does it different somehow?
    // If it's different, we need to switch. Else just stick to it.
    if (vert_hash != context.last_draw_vertex_program_hash || frag_hash != context.last_draw_fragment_program_hash || context.last_depth_replacement != unclamped_depth
        || context.last_shader_blend != shader_blend || (shader_blend != 0 && context.last_blend_color_format != blend_color_format) || context.last_vita_iterators != vita_iterators || context.last_vita_lines != vita_lines) {
        // Need to recompile!
        bool is_compiling = false;
        SharedGLObject program = gl::compile_program(renderer, context, context.record, features, mem, config.shader_cache && !renderer.generated_shaders_stale, config.spirv_shader, gxm_fragment_program.is_maskupdate, &is_compiling);

        if (!program) {
            // Drop the draw. The last draw hashes are left untouched on purpose, so the next
            // draw using this pair goes through the cache lookup again and picks the program
            // up as soon as the driver is done with it.
            LOG_ERROR_IF(!is_compiling, "Fail to get program!");
            if (counts_visibility)
                context.visibility_queries.push_back({ context.visibility_buffer + context.visibility_index, context.visibility_increment, 0 });
            drop_draw_data(context);
            return;
        }

        // Use it
        program_id = program->get();
        context.last_draw_program = program_id;
        context.last_depth_replacement = unclamped_depth;
        context.last_shader_blend = shader_blend;
        context.last_blend_color_format = blend_color_format;
        context.last_vita_iterators = vita_iterators;
        context.last_vita_lines = vita_lines;
    } else {
        program_id = context.last_draw_program;
    }

    if (config.log_active_shaders) {
        const std::string hash_text_f = hex_string(frag_hash);
        const std::string hash_text_v = hex_string(vert_hash);

        LOG_DEBUG("\nVertex  : {}\nFragment: {}", hash_text_v, hash_text_f);
        LOG_DEBUG(fmt::runtime("Vertex default uniform buffer: {}\n"), spdlog::to_hex(context.ubo_data[0], 16));
        LOG_DEBUG(fmt::runtime("Fragment default uniform buffer: {}\n"), spdlog::to_hex(context.ubo_data[SCE_GXM_REAL_MAX_UNIFORM_BUFFER], 16));
    }

    if (!program_id) {
        assert(false && "Should never happen");
        glGetIntegerv(GL_CURRENT_PROGRAM, reinterpret_cast<GLint *>(&program_id));
    }

    if (context.bound_program != program_id) {
        glUseProgram(program_id);
        context.bound_program = program_id;
    }

    const bool use_raw_image = renderer.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(gxm::get_base_format(context.record.color_surface.colorFormat));

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(context.record.color_surface.colorFormat);
    const GLenum surface_format = color::translate_internal_format(base_format);

    const bool both_side_fragment_program_disabled = (context.record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED)
        && ((context.record.back_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED) || (context.record.two_sided == SCE_GXM_TWO_SIDED_DISABLED));

    const bool binds_color_image = reads_frag_color && features.is_programmable_blending_need_to_bind_color_attachment()
        && !both_side_fragment_program_disabled && !use_raw_image;
    if (context.record.color_surface.gamma && renderer.surface_cache.support_srgb_decode && surface_format == GL_RGBA8)
        // sRGB textures cannot be used as images (reads return 0), the shader does the conversion then
        renderer.surface_cache.set_color_surface_srgb(context.record.color_surface.data, !binds_color_image);
    renderer.surface_cache.refresh_gamma_samplings();

    if (reads_frag_color && features.is_programmable_blending_need_to_bind_color_attachment()) {
        GLuint desired_raw_tex = 0;
        GLuint desired_color_tex = 0;
        if (!both_side_fragment_program_disabled) {
            if (use_raw_image)
                desired_raw_tex = context.current_color_attachment;
            else
                desired_color_tex = context.current_color_attachment;
        }
        if (context.bound_raw_image_tex != desired_raw_tex) {
            glBindImageTexture(shader::COLOR_ATTACHMENT_RAW_TEXTURE_SLOT_IMAGE, desired_raw_tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA16UI);
            context.bound_raw_image_tex = desired_raw_tex;
        }
        if (context.bound_color_image_tex != desired_color_tex || (desired_color_tex != 0 && context.bound_color_image_format != surface_format)) {
            glBindImageTexture(shader::COLOR_ATTACHMENT_TEXTURE_SLOT_IMAGE, desired_color_tex, 0, GL_FALSE, 0, GL_READ_WRITE, surface_format);
            context.bound_color_image_tex = desired_color_tex;
            context.bound_color_image_format = surface_format;
        }
    }

    if (renderer.features.use_mask_bit && renderer.mask_used) {
        const GLuint mask_tex = context.render_target->masktexture[0];
        if (context.bound_mask_image_tex != mask_tex) {
            glBindImageTexture(shader::MASK_TEXTURE_SLOT_IMAGE, mask_tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
            context.bound_mask_image_tex = mask_tex;
        }
        if (renderer.support_mask_sampler && context.bound_mask_sampler_tex != mask_tex) {
            glActiveTexture(GL_TEXTURE0 + shader::MASK_TEXTURE_SLOT_SAMPLER);
            glBindTexture(GL_TEXTURE_2D, mask_tex);
            glActiveTexture(GL_TEXTURE0);
            context.bound_mask_sampler_tex = mask_tex;
        }
    }

    shader::RenderVertUniformBlock &vert_ublock = context.current_vert_render_info;
    vert_ublock.viewport_flip = context.record.viewport_flip;
    vert_ublock.viewport_flag = (context.record.viewport_flat) ? 0.0f : 1.0f;
    vert_ublock.z_offset = context.record.z_offset;
    vert_ublock.z_scale = context.record.z_scale;
    vert_ublock.viewport_x_offset = context.record.viewport_xy[0];
    vert_ublock.viewport_y_offset = context.record.viewport_xy[1];
    vert_ublock.viewport_x_scale = context.record.viewport_xy[2];
    vert_ublock.viewport_y_scale = context.record.viewport_xy[3];
    vert_ublock.unclamped_depth = unclamped_depth ? 1.0f : 0.0f;
    vert_ublock.line_width = static_cast<float>(context.record.line_width);
    // the surface is twice as large with MSAA and no downscale, see the resolution multiplier of the fragment shader below
    const bool has_msaa = context.render_target->multisample_mode;
    const bool has_downscale = context.record.color_surface.downscale;
    vert_ublock.units_per_pixel = (has_msaa && !has_downscale) ? 2.0f : ((!has_msaa && has_downscale) ? 0.5f : 1.0f);
    vert_ublock.screen_width = static_cast<float>(context.record.color_surface.width);
    vert_ublock.screen_height = static_cast<float>(context.record.color_surface.height);

    if (memcmp(&context.previous_vert_info, &vert_ublock, sizeof(shader::RenderVertUniformBlock)) != 0) {
        std::pair<std::uint8_t *, std::size_t> allocated_buffer = context.vertex_info_uniform_buffer.allocate(sizeof(shader::RenderVertUniformBlock));
        std::memcpy(allocated_buffer.first, &vert_ublock, sizeof(shader::RenderVertUniformBlock));

        context.previous_vert_info = vert_ublock;

        glBindBufferRange(GL_UNIFORM_BUFFER, 2, context.vertex_info_uniform_buffer.handle(), allocated_buffer.second, sizeof(shader::RenderVertUniformBlock));
    }

    shader::RenderFragUniformBlock &frag_ublock = context.current_frag_render_info;
    if (both_side_fragment_program_disabled) {
        frag_ublock.front_disabled = 0.0f;
        frag_ublock.back_disabled = 0.0f;
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        context.state_cache.color_mask_valid = false;
    } else {
        frag_ublock.front_disabled = (context.record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED) ? 1.0f : 0.0f;
        if (context.record.two_sided == SCE_GXM_TWO_SIDED_DISABLED)
            frag_ublock.back_disabled = frag_ublock.front_disabled;
        else
            frag_ublock.back_disabled = (context.record.back_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED) ? 1.0f : 0.0f;
    }

    // nothing can observe the color of this scene, see cmd_handle_draw
    if (context.record.skip_color_output) {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        context.state_cache.color_mask_valid = false;
    }

    if (context.record.is_maskupdate) {
        context.render_target->mask_clear_value = -1;
        // Tests bypassed in maskupdate
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        context.state_cache.invalidate();

        glBindFramebuffer(GL_FRAMEBUFFER, context.render_target->maskbuffer[0]);
    }
    frag_ublock.writing_mask = context.record.writing_mask;
    frag_ublock.use_raw_image = static_cast<float>(use_raw_image);
    // must match the format used by the surface cache
    frag_ublock.is_srgb = (context.record.color_surface.gamma && renderer.surface_cache.support_srgb_decode && surface_format == GL_RGBA8) ? 1.0f : 0.0f;
    frag_ublock.res_multiplier = renderer.res_multiplier;
    if (context.cached_res_multiplier != renderer.res_multiplier) {
        context.cached_res_multiplier = renderer.res_multiplier;
        context.cached_surface_lod = std::log2(renderer.res_multiplier);
    }
    frag_ublock.surface_lod = context.cached_surface_lod;
    frag_ublock.line_width = static_cast<float>(context.record.line_width);
    if (has_msaa && !has_downscale)
        frag_ublock.res_multiplier *= 2;
    else if (!has_msaa && has_downscale)
        frag_ublock.res_multiplier /= 2;

    if (memcmp(&context.previous_frag_info, &frag_ublock, sizeof(shader::RenderFragUniformBlock)) != 0) {
        std::pair<std::uint8_t *, std::size_t> allocated_buffer = context.fragment_info_uniform_buffer.allocate(sizeof(shader::RenderFragUniformBlock));
        std::memcpy(allocated_buffer.first, &frag_ublock, sizeof(shader::RenderFragUniformBlock));

        context.previous_frag_info = frag_ublock;

        glBindBufferRange(GL_UNIFORM_BUFFER, 3, context.fragment_info_uniform_buffer.handle(), allocated_buffer.second, sizeof(shader::RenderFragUniformBlock));
    }

    // Upload vertex stream
    sync_vertex_streams_and_attributes(renderer, context, context.record, mem);

    GLenum mode = translate_primitive(type);
    const GLenum gl_type = format == SCE_GXM_INDEX_FORMAT_U16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;

    // A texture barrier only makes the writes of the previous draws visible: when primitives of the same draw overlap,
    // a fragment can read the color before an earlier primitive of the draw wrote it. With high accuracy, draw each
    // primitive on its own with a barrier in between, as the Vulkan renderer does without rasterization order access.
    // This is slow when the GPU is the bottleneck, so standard accuracy keeps a single draw.
    // gl_InstanceID would not count instances drawn one by one, so instanced draws are left as they are.
    const bool order_primitives = config.current_config.high_accuracy && reads_frag_color
        && features.should_use_texture_barrier() && instance_count == 1;
    const bool expand_to_triangles = order_primitives && (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN);

    // Upload index data.
    const GLsizeiptr index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;
    const std::size_t upload_count = expand_to_triangles ? (count > 2 ? (count - 2) * 3 : 0) : count;
    const std::size_t index_buffer_size = index_size * upload_count;

    const bool use_float_blend_fb = use_raw_image && !context.record.is_maskupdate
        && !fragment_program_gxp.is_frag_color_used()
        && (host_blends ? static_cast<const GLFragmentProgram *>(gxm_fragment_program.renderer_data.get())->host_blend_enabled
                        : static_cast<const GLFragmentProgram *>(gxm_fragment_program.renderer_data.get())->blend_enabled);
    GLuint float_blend_fb = 0;
    if (use_float_blend_fb) {
        float_blend_fb = renderer.surface_cache.retrieve_float_blend_framebuffer_handle(context.current_color_attachment, context.current_ds_attachment);
        if (float_blend_fb) {
            glBindFramebuffer(GL_FRAMEBUFFER, float_blend_fb);
            if (features.support_texture_barrier)
                glTextureBarrier();
            // earlier draws may have stored the color through an image
            if (features.should_use_shader_interlock())
                glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT);
        }
    }

    // Restore context for normal draws
    const auto restore_state = [&]() {
        if (float_blend_fb) {
            if (features.support_texture_barrier)
                glTextureBarrier();
            glBindFramebuffer(GL_FRAMEBUFFER, context.current_framebuffer);
        }
        if (context.record.is_maskupdate) {
            sync_depth_data(renderer, context.record);
            sync_stencil_data(context.record, mem);
            // sync_stencil_data writes every stencil bit, restore the write masks
            sync_stencil_func(context, context.record, true);
            sync_stencil_func(context, context.record, false);
            glBindFramebuffer(GL_FRAMEBUFFER, context.current_framebuffer);
        }

        if (both_side_fragment_program_disabled || context.record.skip_color_output) {
            sync_blending(context, context.record, features, mem);
        }
    };

    std::pair<std::uint8_t *, std::size_t> index_gpu_ptr = context.index_stream_ring_buffer.allocate(index_buffer_size);
    if (!index_gpu_ptr.first) {
        LOG_ERROR("Failed to allocate index stream ring buffer data from GPU!");
        restore_state();
        return;
    }

    if (expand_to_triangles) {
        // The same triangles, with their vertices in the same order, as GL makes of the strip or fan
        const auto expand = [&](auto *dst, const auto *src) {
            for (std::size_t i = 0; i + 2 < count; i++) {
                const bool odd = mode == GL_TRIANGLE_STRIP && (i & 1);
                dst[i * 3 + 0] = mode == GL_TRIANGLE_FAN ? src[0] : src[odd ? i + 1 : i];
                dst[i * 3 + 1] = src[odd ? i : i + 1];
                dst[i * 3 + 2] = src[i + 2];
            }
        };
        if (format == SCE_GXM_INDEX_FORMAT_U16)
            expand(reinterpret_cast<std::uint16_t *>(index_gpu_ptr.first), static_cast<const std::uint16_t *>(indices));
        else
            expand(reinterpret_cast<std::uint32_t *>(index_gpu_ptr.first), static_cast<const std::uint32_t *>(indices));
        mode = GL_TRIANGLES;
        count = upload_count;
    } else {
        std::memcpy(index_gpu_ptr.first, indices, index_buffer_size);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, context.index_stream_ring_buffer.handle());

    const std::uint32_t used_mipmap_units = static_cast<std::uint32_t>(gxm_fragment_program.renderer_data->textures_used.to_ulong()) & context.self_sampling_mipmap_units;
    if (used_mipmap_units) {
        if (features.should_use_shader_interlock())
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + std::countr_zero(used_mipmap_units)));
        // the unit may sample the sRGB view sync_texture bound, which shares the mips of the storage
        // and must average them decoded
        GLint sampled_texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &sampled_texture);
        const GLuint view = renderer.surface_cache.srgb_view_of(context.current_color_attachment);
        generate_surface_mipmaps((view && static_cast<GLuint>(sampled_texture) == view) ? view : context.current_color_attachment, renderer.res_multiplier);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(sampled_texture));
    }

    // The shader reads the color attachment whenever it uses the fragment color, so writes from the previous draws
    // must be made visible to it, native color or not
    bool color_synced = false;
    if (reads_frag_color || fragment_program_gxp.is_native_color()) {
        if (features.should_use_shader_interlock() && !config.spirv_shader) {
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            color_synced = true;
        } else if (features.should_use_texture_barrier()) {
            // Needs texture barrier
            glTextureBarrier();
            color_synced = true;
        }
    }
    if (!color_synced && !context.self_sampling_indices.empty()) {
        if (features.support_texture_barrier) {
            glTextureBarrier();
        } else {
            glActiveTexture(GL_TEXTURE0 + context.self_sampling_indices[0]);
            const float mipmap_res_multiplier = used_mipmap_units ? renderer.res_multiplier : 1.0f;
            std::uint64_t ping_pong = renderer.surface_cache.retrieve_ping_pong_color_surface_texture_handle(context.record.color_surface.data, mipmap_res_multiplier);
            if (ping_pong != 0) {
                for (std::size_t i = 0; i < context.self_sampling_indices.size(); i++) {
                    glActiveTexture(GL_TEXTURE0 + context.self_sampling_indices[i]);
                    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(ping_pong));
                }
            }
        }
    }

    GLuint visibility_query = 0;
    if (counts_visibility && both_side_fragment_program_disabled && fragment_program_gxp.is_discard_used()) {
        // the disabled program still runs here, its discards must not hide the samples
        context.visibility_queries.push_back({ context.visibility_buffer + context.visibility_index, context.visibility_increment, 0 });
    } else if (counts_visibility) {
        if (renderer.free_visibility_queries.empty()) {
            glGenQueries(1, &visibility_query);
        } else {
            visibility_query = renderer.free_visibility_queries.back();
            renderer.free_visibility_queries.pop_back();
        }
        context.visibility_queries.push_back({ context.visibility_buffer + context.visibility_index, context.visibility_increment, visibility_query });
        glBeginQuery(GL_SAMPLES_PASSED, visibility_query);
    }

    // The geometry shader draws lines as filled quads which may face either way: fill them, cull none of them and
    // give both faces the stencil state of the front, the state the Vita uses for lines
    auto &cache = context.state_cache;
    if (vita_lines) {
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glDisable(GL_CULL_FACE);
        // the polygon offset is not for lines, and these quads stay lines
        if (renderer.depth_bias_active)
            glPolygonOffset(0.0f, 0.0f);
        if (context.record.two_sided == SCE_GXM_TWO_SIDED_ENABLED) {
            // the GXM front state is on GL_FRONT (see sync_stencil_func), the faces facing the other way get it too
            glStencilOpSeparate(GL_BACK, translate_stencil_op_gl(context.record.front_stencil_state_op.stencil_fail),
                translate_stencil_op_gl(context.record.front_stencil_state_op.depth_fail), translate_stencil_op_gl(context.record.front_stencil_state_op.depth_pass));
            glStencilFuncSeparate(GL_BACK, translate_stencil_func_gl(context.record.front_stencil_state_op.func),
                context.record.front_stencil_state_values.ref, context.record.front_stencil_state_values.compare_mask);
            glStencilMaskSeparate(GL_BACK, context.record.front_stencil_state_values.write_mask);
            cache.stencil_back.valid = false;
        }
    }

    // Draw.
    if (order_primitives) {
        const std::size_t per_primitive = mode == GL_POINTS ? 1 : (mode == GL_LINES ? 2 : 3);
        for (std::size_t first = 0; first + per_primitive <= count; first += per_primitive) {
            // the barrier before the first primitive was issued above
            if (first)
                glTextureBarrier();
            glDrawElementsBaseVertex(mode, static_cast<GLsizei>(per_primitive), gl_type, reinterpret_cast<const void *>(index_gpu_ptr.second + first * index_size), base_vertex);
        }
    } else if (instance_count == 1) {
        glDrawElementsBaseVertex(mode, static_cast<GLsizei>(count), gl_type, reinterpret_cast<const void *>(index_gpu_ptr.second), base_vertex);
    } else {
        glDrawElementsInstancedBaseVertex(mode, static_cast<GLsizei>(count), gl_type, reinterpret_cast<const void *>(index_gpu_ptr.second), instance_count, base_vertex);
    }

    if (visibility_query)
        glEndQuery(GL_SAMPLES_PASSED);

    restore_state();

    if (vita_lines) {
        // let the next syncs set them again
        cache.polygon_mode_valid = false;
        sync_polygon_mode(context, context.record.front_polygon_mode, true);
        cache.cull_valid = false;
        sync_cull(context, context.record);
        if (renderer.depth_bias_active)
            glPolygonOffset(static_cast<GLfloat>(cache.depth_bias_factor), static_cast<GLfloat>(cache.depth_bias_unit));
        if (context.record.two_sided == SCE_GXM_TWO_SIDED_ENABLED) {
            // the guest's back state again, which the next draw needs
            cache.stencil_back.valid = false;
            sync_stencil_func(context, context.record, true);
        }
    }

    context.last_draw_vertex_program_hash = vert_hash;
    context.last_draw_fragment_program_hash = frag_hash;
    if (context.record.color_surface.gamma)
        renderer.surface_cache.flush_srgb_attachment(context.current_color_attachment);

    context.vertex_stream_ring_buffer.draw_call_done();
    context.index_stream_ring_buffer.draw_call_done();
    context.vertex_uniform_stream_ring_buffer.draw_call_done();
    context.fragment_uniform_stream_ring_buffer.draw_call_done();
    context.vertex_info_uniform_buffer.draw_call_done();
    context.fragment_info_uniform_buffer.draw_call_done();

    clear_previous_uniform_storage(context);
}
} // namespace renderer::gl

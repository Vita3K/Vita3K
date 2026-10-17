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

namespace renderer {

static void set_texture_info(ShaderProgram &shader, const SceGxmProgram &program) {
    shader.textures_used = gxp::get_textures_used(program);
    shader.texture_count = std::bit_width(shader.textures_used.to_ulong());
    shader.cube_textures.reset();
    for (uint32_t i = 0; i < program.parameter_count; ++i) {
        const auto &parameter = program.program_parameters()[i];
        if (parameter.category == SCE_GXM_PARAMETER_CATEGORY_SAMPLER && parameter.is_sampler_cube())
            shader.cube_textures.set(parameter.resource_index);
    }
}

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
    MemState *target_mem = helper.pop<MemState *>();
    const bool select_context = helper.pop<bool>();
    bool result = false;

    switch (renderer.current_backend) {
    case Backend::OpenGL: {
        result = gl::create(*ctx);
        break;
    }

    case Backend::Vulkan: {
        result = vulkan::create(dynamic_cast<vulkan::VKState &>(renderer), *ctx, *target_mem);
        break;
    }

    default: {
        REPORT_MISSING(renderer.current_backend);
        break;
    }
    }

    if (!result || !*ctx) {
        complete_command(renderer, helper, 0);
        return;
    }
    (*ctx)->address_space = target_mem;
    if (select_context)
        renderer.context = ctx->get();

    // fill with default values
    (*ctx)->shader_hints = {
        .attributes = nullptr,
        .color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR
    };
    std::fill_n((*ctx)->shader_hints.vertex_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::fill_n((*ctx)->shader_hints.fragment_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);

    complete_command(renderer, helper, result);
}

COMMAND(handle_destroy_context) {
    TRACY_FUNC_COMMANDS(handle_destroy_context);
    std::unique_ptr<Context> *ctx = helper.pop<std::unique_ptr<Context> *>();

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
    MemState *target_mem = helper.pop<MemState *>();
    const Ptr<void> addr = helper.pop<Ptr<void>>();
    const uint32_t size = helper.pop<uint32_t>();

    if (renderer.current_backend == Backend::Vulkan) {
        if (!dynamic_cast<vulkan::VKState &>(renderer).map_memory(*target_mem, addr, size)) {
            complete_command(renderer, helper, CommandErrorBackendFailure);
            return;
        }
    }

    complete_command(renderer, helper, 0);
}

COMMAND(handle_memory_unmap) {
    TRACY_FUNC_COMMANDS(handle_memory_unmap);

    MemState *target_mem = helper.pop<MemState *>();
    const Ptr<void> addr = helper.pop<Ptr<void>>();

    if (renderer.current_backend == Backend::Vulkan) {
        if (!dynamic_cast<vulkan::VKState &>(renderer).unmap_memory(*target_mem, addr)) {
            complete_command(renderer, helper, CommandErrorBackendFailure);
            return;
        }
    }

    complete_command(renderer, helper, 0);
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
    set_texture_info(*fp, program);

    return true;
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
    set_texture_info(*vp, program);

    if (vp->attribute_infos.empty() && !gxp::has_attribute_symbols(program)) {
        // Insert some symbols here
        if (program.primary_reg_count != 0) {
            for (size_t i = 0; i < attributes.size(); i++) {
                vp->attribute_infos.emplace(attributes[i].regIndex, shader::usse::AttributeInformation(static_cast<uint16_t>(i), SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
            }
        }
    }

    for (const auto &attribute : attributes) {
        auto info = vp->attribute_infos.lower_bound(attribute.regIndex);
        const bool untyped = attribute.format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED;
        const uint32_t end_register = attribute.regIndex + attribute.componentCount;
        for (; info != vp->attribute_infos.end(); ++info) {
            if (info->first != attribute.regIndex && (!untyped || !info->second.regformat || info->first >= end_register))
                break;

            // An untyped fetch may cover several shader parameters in consecutive PA registers.
            const uint32_t byte_offset = attribute.offset + static_cast<uint32_t>(info->first - attribute.regIndex) * 4;
            vp->attribute_bindings.push_back({ attribute.streamIndex, byte_offset, attribute.format, attribute.componentCount, info->second });
            if (!untyped)
                break;
        }
    }

    for (uint32_t i = 0; i < program.parameter_count; ++i) {
        const auto &parameter = program.program_parameters()[i];
        if (parameter.category != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE
            || parameter.semantic == SCE_GXM_PARAMETER_SEMANTIC_INDEX
            || parameter.semantic == SCE_GXM_PARAMETER_SEMANTIC_INSTANCE
            || !gxp::is_attribute_used(program, parameter))
            continue;
        const auto &info = vp->attribute_infos.at(parameter.resource_index);
        if (std::none_of(vp->attribute_bindings.begin(), vp->attribute_bindings.end(), [&](const auto &binding) { return binding.info.location == info.location; })) {
            LOG_WARN("Vertex shader {} has no stream for location {} (PA {}, type {}, components {})",
                hex_string(vp->hash), info.location, parameter.resource_index, static_cast<uint32_t>(info.gxm_type), info.component_count);
            for (const auto &attribute : attributes)
                LOG_WARN("Vertex fetch: PA {}, words/components {}, format {}, stream {}, byte offset {}", attribute.regIndex, attribute.componentCount,
                    static_cast<uint32_t>(attribute.format), attribute.streamIndex, attribute.offset);
        }
    }

    return true;
}

void create(SceGxmSyncObject *sync, State &state) {
    // Set as if the last display was already done
    sync->state().last_display = 0;
    sync->state().timestamp_current = 0;
    sync->state().timestamp_ahead = 0;
    sync->state().being_deleted = false;
}

void destroy(SceGxmSyncObject *sync, State &state) {
    // nothing to do right now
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

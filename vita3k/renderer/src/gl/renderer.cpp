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
#include <renderer/shaders.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/types.h>

#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>

#include <display/state.h>
#include <features/state.h>
#include <gxm/state.h>

#include <overlay/display_manager.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <mem/functions.h>
#include <util/align.h>
#include <util/log.h>

#include <SDL3/SDL_cpuinfo.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <future>
#include <map>
#include <mutex>
#include <string_view>

namespace renderer::gl {

GLContext::GLContext()
    : vertex_stream_ring_buffer(GL_ARRAY_BUFFER, MiB(128))
    , index_stream_ring_buffer(GL_ELEMENT_ARRAY_BUFFER, MiB(64))
    , vertex_uniform_stream_ring_buffer(GL_SHADER_STORAGE_BUFFER, MiB(256))
    , fragment_uniform_stream_ring_buffer(GL_SHADER_STORAGE_BUFFER, MiB(256))
    , vertex_info_uniform_buffer(GL_UNIFORM_BUFFER, MiB(8))
    , fragment_info_uniform_buffer(GL_UNIFORM_BUFFER, MiB(8)) {
    std::memset(&previous_vert_info, 0, sizeof(shader::RenderVertUniformBlock));
    std::memset(&previous_frag_info, 0, sizeof(shader::RenderFragUniformBlock));
    bound_samplers.fill(0xFFFFFFFFu);
}

GLContext::~GLContext() {
    for (const auto &query : visibility_queries) {
        if (query.query)
            glDeleteQueries(1, &query.query);
    }
    for (const auto &[mode, sampler] : point_surface_samplers)
        glDeleteSamplers(1, &sampler);
}

static GLenum translate_blend_func(SceGxmBlendFunc src) {
    R_PROFILE(__func__);

    switch (src) {
    case SCE_GXM_BLEND_FUNC_ADD:
        return GL_FUNC_ADD;
    case SCE_GXM_BLEND_FUNC_SUBTRACT:
        return GL_FUNC_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT:
        return GL_FUNC_REVERSE_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_MIN:
        return GL_MIN;
    case SCE_GXM_BLEND_FUNC_MAX:
        return GL_MAX;
    default:
        return GL_FUNC_ADD;
    }
}

static GLenum translate_blend_factor(SceGxmBlendFactor src) {
    R_PROFILE(__func__);

    switch (src) {
    case SCE_GXM_BLEND_FACTOR_ZERO:
        return GL_ZERO;
    case SCE_GXM_BLEND_FACTOR_ONE:
        return GL_ONE;
    case SCE_GXM_BLEND_FACTOR_SRC_COLOR:
        return GL_SRC_COLOR;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
        return GL_ONE_MINUS_SRC_COLOR;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA:
        return GL_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
        return GL_ONE_MINUS_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_DST_COLOR:
        return GL_DST_COLOR;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
        return GL_ONE_MINUS_DST_COLOR;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA:
        return GL_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
        return GL_ONE_MINUS_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE:
        return GL_SRC_ALPHA_SATURATE;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA_SATURATE:
        return GL_DST_ALPHA; // TODO Not supported.
    default:
        return GL_ZERO;
    }
}

void bind_fundamental(GLContext &context) {
    // Bind the vertex array and element buffer.
    glBindVertexArray(context.vertex_array[0]);
}

static void after_callback(const char *name, void *funcptr, int len_args, ...) {
    for (GLenum error = glad_glGetError(); error != GL_NO_ERROR; error = glad_glGetError()) {
        LOG_ERROR("OpenGL: {} set error {}.", name, error);
    }
}

#ifndef NDEBUG
static void debug_output_callback(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length,
    const GLchar *message, const void *userParam) {
    const char *type_str = nullptr;

    switch (type) {
    case GL_DEBUG_TYPE_ERROR:
        type_str = "ERROR";
        break;
    case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR:
        type_str = "DEPRECATED_BEHAVIOR";
        break;
    case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR:
        type_str = "UNDEFINED_BEHAVIOR";
        break;
    case GL_DEBUG_TYPE_PORTABILITY:
        type_str = "PORTABILITY";
        break;
    case GL_DEBUG_TYPE_PERFORMANCE:
        type_str = "PERFORMANCE";
        break;
    case GL_DEBUG_TYPE_OTHER:
        type_str = "OTHER";
        break;
    default:
        type_str = "UNKTYPE";
        break;
    }

    const char *severity_fmt = nullptr;
    switch (severity) {
    case GL_DEBUG_SEVERITY_LOW:
        severity_fmt = "LOW";
        break;
    case GL_DEBUG_SEVERITY_MEDIUM:
        severity_fmt = "MEDIUM";
        break;
    case GL_DEBUG_SEVERITY_HIGH:
        severity_fmt = "HIGH";
        break;
    default:
        severity_fmt = "UNKSERV";
        break;
    }

    LOG_DEBUG("[OPENGL - {} - {}] {}", type_str, severity_fmt, message);
}
#endif

// The functions of GL_AMD_gpu_shader_half_float, such as packFloat2x16, need GLSL 4.50: with 4.30 the RX 9070 XT's
// driver takes the half types but not them. Compile them, with the header of the translated shaders, before using them
// in case a driver lists the extension without them.
static bool compiles_amd_half_float() {
    const char *source = "#version 450\n"
                         "#extension GL_AMD_gpu_shader_half_float : require\n"
                         "layout(location = 0) out vec4 color;\n"
                         "uniform uint value;\n"
                         "void main() {\n"
                         "    vec2 halves = vec2(unpackFloat2x16(value));\n"
                         "    color = vec4(uintBitsToFloat(packFloat2x16(f16vec2(halves))), halves, 0.0);\n"
                         "}\n";
    const GLuint shader = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    glDeleteShader(shader);
    return compiled == GL_TRUE;
}

bool create(std::unique_ptr<State> &state, const Config &config) {
    auto &gl_state = dynamic_cast<GLState &>(*state);

    static renderer::FrameHost *s_frame = nullptr;
    s_frame = gl_state.frame;
#ifdef __ANDROID__
    gladLoadGLES2Loader([](const char *name) -> void * {
#else
    gladLoadGLLoader([](const char *name) -> void * {
#endif
        return s_frame->get_proc_address(name);
    });

    // glad_set_post_callback(after_callback);
    // Detect GPU and features

    const char *gl_version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    gl_version = gl_version ? gl_version : "Unknown";

    const char *gl_shading_language_version = reinterpret_cast<const char *>(glGetString(GL_SHADING_LANGUAGE_VERSION));
    gl_shading_language_version = gl_shading_language_version ? gl_shading_language_version : "Unknown";

    LOG_INFO("GPU = {}", state->get_gpu_name());
    LOG_INFO("GL_VERSION = {}", gl_version);
    LOG_INFO("GL_SHADING_LANGUAGE_VERSION = {}", gl_shading_language_version);

#ifndef NDEBUG
    glDebugMessageCallback(reinterpret_cast<GLDEBUGPROC>(debug_output_callback), nullptr);
#endif

    int total_extensions = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &total_extensions);

    bool support_amd_half_float = false;
    std::unordered_map<std::string, bool *> check_extensions = {
        { "GL_ARB_fragment_shader_interlock", &gl_state.features.support_shader_interlock },
        { "GL_ARB_texture_barrier", &gl_state.features.support_texture_barrier },
        { "GL_EXT_shader_framebuffer_fetch", &gl_state.features.direct_fragcolor },
        { "GL_ARB_gl_spirv", &gl_state.features.spirv_shader },
        { "GL_ARB_get_texture_sub_image", &gl_state.features.support_get_texture_sub_image },
        { "GL_EXT_shader_image_load_formatted", &gl_state.features.support_unknown_format },
        { "GL_EXT_texture_sRGB_decode", &gl_state.surface_cache.support_srgb_decode },
#ifndef __ANDROID__
        { "GL_NV_depth_buffer_float", &gl_state.surface_cache.support_unclamped_depth },
#endif
        // Deliberately not part of FeatureState: this does not change the shaders we generate,
        // so it must not end up in get_features_mask() and invalidate the shader cache.
        { "GL_ARB_parallel_shader_compile", &gl_state.support_parallel_shader_compile },
        { "GL_KHR_parallel_shader_compile", &gl_state.support_parallel_shader_compile },
#ifndef __ANDROID__
        { "GL_ARB_clip_control", &gl_state.features.support_zero_to_one_depth },
#endif
        { "GL_AMD_gpu_shader_half_float", &support_amd_half_float },
    };

    for (int i = 0; i < total_extensions; i++) {
        const std::string extension = reinterpret_cast<const GLchar *>(glGetStringi(GL_EXTENSIONS, i));
        auto find_result = check_extensions.find(extension);

        if (find_result != check_extensions.end()) {
            *find_result->second = true;
            check_extensions.erase(find_result);
        }
    }

    if (gl_state.surface_cache.support_unclamped_depth) {
        gl_state.clear_depth_unclamped = reinterpret_cast<decltype(gl_state.clear_depth_unclamped)>(s_frame->get_proc_address("glClearDepthdNV"));
        gl_state.surface_cache.support_unclamped_depth = gl_state.clear_depth_unclamped != nullptr;
    }

    LOG_INFO("OpenGL unnormalized depth: {}", gl_state.surface_cache.support_unclamped_depth ? "NV floating depth enabled" : "normalized fallback");
#ifndef __ANDROID__
    gl_state.support_vertex_attrib_binding = glBindVertexBuffer && glVertexAttribFormat && glVertexAttribIFormat && glVertexAttribBinding && glVertexBindingDivisor;
#endif

#ifndef __ANDROID__
    // Depth clamped to 0 must stay exactly 0, which the [-1,1] remap in the shader does not guarantee
    if (gl_state.features.support_zero_to_one_depth && glClipControl)
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    else
        gl_state.features.support_zero_to_one_depth = false;
#endif

    if (gl_state.features.direct_fragcolor) {
        LOG_INFO("Your GPU supports direct access to last fragment color. Your performance with programmable blending games will be optimized.");
    } else if (gl_state.features.support_shader_interlock) {
        LOG_INFO("Your GPU supports shader interlock, some games that use programmable blending will have better performance.");
    } else if (gl_state.features.support_texture_barrier) {
        LOG_INFO("Your GPU only supports texture barrier, performance may not be good on programmable blending games.");
        LOG_WARN("Consider upgrading to a GPU that has shader interlock.");
        if (config.current_config.high_accuracy)
            LOG_INFO("High accuracy: programmable blending is drawn one primitive at a time");
    } else {
        LOG_INFO("Your GPU doesn't support extensions that make programmable blending possible. Some games may have broken graphics.");
        LOG_WARN("Consider updating your graphics drivers or upgrading your GPU.");
    }

    if (gl_state.support_parallel_shader_compile) {
        using MaxShaderCompilerThreadsProc = void (*)(GLuint);

        // Not available through glad, so resolve it by hand. Android only ships the KHR variant.
        auto max_shader_compiler_threads = reinterpret_cast<MaxShaderCompilerThreadsProc>(
            s_frame->get_proc_address("glMaxShaderCompilerThreadsARB"));
        if (!max_shader_compiler_threads)
            max_shader_compiler_threads = reinterpret_cast<MaxShaderCompilerThreadsProc>(
                s_frame->get_proc_address("glMaxShaderCompilerThreadsKHR"));

        if (max_shader_compiler_threads) {
            // 0xFFFFFFFF asks for the implementation defined maximum, ie let the driver decide.
            max_shader_compiler_threads(0xFFFFFFFFu);
            LOG_INFO("Your GPU supports parallel shader compilation.");
        } else {
            LOG_WARN("Parallel shader compilation is advertised but glMaxShaderCompilerThreads is missing.");
            gl_state.support_parallel_shader_compile = false;
        }
    } else {
        LOG_INFO("Your GPU doesn't support parallel shader compilation, shader compilation may cause stutters.");
    }

#ifdef __ANDROID__
    gl_state.features.use_mask_bit = false;
#else
    // Some AMD integrated GPUs return zero from imageLoad() on the mask texture after
    // sync_mask() cleared it with glClearTexImage (fast clear metadata is not resolved
    // for read-only image bindings), which turns the whole frame black.
    gl_state.features.use_mask_bit = !config.current_config.disable_mask_bit;
    if (config.current_config.disable_mask_bit)
        LOG_WARN("Mask bit emulation is disabled by the settings");
#endif

    // packHalf2x16 truncates on AMD, where a Vita rounds each half to the nearest. AMD's half floats convert
    // rounding to nearest, in one instruction. The SPIR-V path keeps packHalf2x16: OpenGL SPIR-V has no Float16
    // capability.
    gl_state.features.use_f16_conversion = support_amd_half_float && !config.spirv_shader && compiles_amd_half_float();
    if (gl_state.features.use_f16_conversion)
        LOG_INFO("Converting halves with GL_AMD_gpu_shader_half_float");
    else if (support_amd_half_float && !config.spirv_shader)
        LOG_WARN("GL_AMD_gpu_shader_half_float is listed but its packFloat2x16 does not compile, packing halves with packHalf2x16");
    gl_state.features.emulate_vita_precision = config.current_config.high_accuracy;

    // The mask sampler of SPIR-V shaders needs its own unit, and a place among the samplers of the
    // fragment stage next to the ones of the guest
    GLint max_combined_units = 0;
    GLint max_fragment_units = 0;
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_combined_units);
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_fragment_units);
    gl_state.support_mask_sampler = max_combined_units > shader::MASK_TEXTURE_SLOT_SAMPLER && max_fragment_units > SCE_GXM_MAX_TEXTURE_UNITS;
    if (gl_state.features.use_mask_bit && gl_state.features.spirv_shader && !gl_state.support_mask_sampler) {
        LOG_WARN("SPIR-V shaders are not used: the context has no texture unit left for the mask");
        gl_state.features.spirv_shader = false;
    }
    gl_state.spirv_amd_glsl_fallback = gl_state.features.spirv_shader && is_amd_driver();

    // blending into the raw storage goes through a float view of it
    gl_state.features.preserve_f16_nan_as_u16 = !gl_state.features.direct_fragcolor && glTextureView;

    return gl_state.init();
}

bool GLState::init() {
    if (!screen_renderer.init(static_assets, surface_cache.support_srgb_decode)) {
        LOG_ERROR("Failed to initialize screen renderer");
        return false;
    }

    init_overlay_font_dirs();

    if (!overlay_renderer.init(static_assets, vita_fs_path, sys_lang)) {
        LOG_WARN("Failed to initialize overlay renderer, overlays will be disabled");
    }

    update_shader_version();

    return true;
}

void GLState::update_shader_version() {
    shader_version = fmt::format("v{}{}{}", shader::CURRENT_VERSION, (features.use_mask_bit && !mask_used) ? "nm" : "", side_disable_used ? "" : "ns");
}

void GLState::late_init(const Config &cfg, const std::string_view game_id, MemState &mem) {
    texture_cache.init(cfg.hashless_texture_cache, texture_folder(), game_id);
}

bool create(std::unique_ptr<Context> &context) {
    R_PROFILE(__func__);

    context = std::make_unique<GLContext>();
    GLContext *gl_context = reinterpret_cast<GLContext *>(context.get());

    const bool init_result = gl_context->vertex_array.init(glGenVertexArrays, glDeleteVertexArrays);

    if (!init_result) {
        return false;
    }

    return true;
}

bool create(GLState &state, std::unique_ptr<RenderTarget> &rt, const SceGxmRenderTargetParams &params, const FeatureState &features) {
    R_PROFILE(__func__);

    rt = std::make_unique<GLRenderTarget>();
    GLRenderTarget *render_target = reinterpret_cast<GLRenderTarget *>(rt.get());

    if (state.features.use_mask_bit && !render_target->maskbuffer.init(glGenFramebuffers, glDeleteFramebuffers)) {
        return false;
    }

    render_target->width = static_cast<uint16_t>(params.width * state.res_multiplier);
    render_target->height = static_cast<uint16_t>(params.height * state.res_multiplier);

    render_target->attachments.init(glGenTextures, glDeleteTextures);

    glBindTexture(GL_TEXTURE_2D, render_target->attachments[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, render_target->width, render_target->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glBindTexture(GL_TEXTURE_2D, render_target->attachments[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, render_target->width, render_target->height, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);

    if (state.features.use_mask_bit) {
        render_target->masktexture.init(glGenTextures, glDeleteTextures);
        glBindTexture(GL_TEXTURE_2D, render_target->masktexture[0]);
        // we need to make the masktexture format immutable, otherwise image load operations
        // won't work on mesa drivers
        const uint16_t mask_scale = (params.multisampleMode == SCE_GXM_MULTISAMPLE_4X) ? 2 : 1;
        render_target->mask_width = render_target->width * mask_scale;
        render_target->mask_height = render_target->height * mask_scale;
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, render_target->mask_width, render_target->mask_height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, render_target->maskbuffer[0]);
        glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, render_target->masktexture[0], 0);
        GLenum drawbuffers[1] = { GL_COLOR_ATTACHMENT0 };
        glDrawBuffers(1, drawbuffers);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    return true;
}

bool create(std::unique_ptr<FragmentProgram> &fp, GLState &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend) {
    R_PROFILE(__func__);

    fp = std::make_unique<GLFragmentProgram>();
    GLFragmentProgram *frag_program_gl = reinterpret_cast<GLFragmentProgram *>(fp.get());

    // Translate blending.
    if (blend != nullptr) {
        frag_program_gl->color_mask_red = ((blend->colorMask & SCE_GXM_COLOR_MASK_R) != 0) ? GL_TRUE : GL_FALSE;
        frag_program_gl->color_mask_green = ((blend->colorMask & SCE_GXM_COLOR_MASK_G) != 0) ? GL_TRUE : GL_FALSE;
        frag_program_gl->color_mask_blue = ((blend->colorMask & SCE_GXM_COLOR_MASK_B) != 0) ? GL_TRUE : GL_FALSE;
        frag_program_gl->color_mask_alpha = ((blend->colorMask & SCE_GXM_COLOR_MASK_A) != 0) ? GL_TRUE : GL_FALSE;
        frag_program_gl->blend_enabled = (blend->colorFunc != SCE_GXM_BLEND_FUNC_NONE) || (blend->alphaFunc != SCE_GXM_BLEND_FUNC_NONE);
        frag_program_gl->color_func = translate_blend_func(blend->colorFunc);
        frag_program_gl->color_src = translate_blend_factor(blend->colorSrc);
        frag_program_gl->color_dst = translate_blend_factor(blend->colorDst);
        frag_program_gl->alpha_func = translate_blend_func(blend->alphaFunc);
        frag_program_gl->alpha_src = translate_blend_factor(blend->alphaSrc);
        frag_program_gl->alpha_dst = translate_blend_factor(blend->alphaDst);
    }

    return true;
}

bool create(std::unique_ptr<VertexProgram> &vp, GLState &state, const SceGxmProgram &program) {
    R_PROFILE(__func__);
    static std::atomic<uint64_t> next_vertex_program_id{ 1 };
    auto gl_vp = std::make_unique<GLVertexProgram>();
    gl_vp->id = next_vertex_program_id.fetch_add(1, std::memory_order_relaxed);
    vp = std::move(gl_vp);

    return true;
}

void set_context(GLState &state, GLContext &context, const MemState &mem, const GLRenderTarget *rt, const FeatureState &features) {
    R_PROFILE(__func__);

    if (state.last_scene_context != &context) {
        context.invalidate_host_bindings();
        state.last_scene_context = &context;
    }
    // a deleted render target or surface may hand its texture name to a new one between scenes
    context.bound_color_image_tex = ~0u;
    context.bound_raw_image_tex = ~0u;
    context.bound_mask_image_tex = ~0u;
    context.bound_mask_sampler_tex = ~0u;

    bind_fundamental(context);

    if (rt) {
        context.render_target = rt;
    } else {
        context.render_target = reinterpret_cast<const GLRenderTarget *>(context.current_render_target);
    }

    state.surface_cache.set_render_target(context.render_target);

    SceGxmColorSurface *color_surface_fin = &context.record.color_surface;
    if (color_surface_fin->data.address() == 0) {
        color_surface_fin = nullptr;
        // As with Vulkan, draw a multisampled scene without color surface at the render target size:
        // its depth is stretched to one texel per sample when sampled
        context.record.color_surface.downscale = context.render_target && context.render_target->multisample_mode;
    }

    SceGxmDepthStencilSurface *ds_surface_fin = &context.record.depth_stencil_surface;
    if ((ds_surface_fin->depth_data.address() == 0) && (ds_surface_fin->stencil_data.address() == 0)) {
        ds_surface_fin = nullptr;
    }

    GLuint current_color_attachment_handle = 0;
    GLuint current_ds_attachment_handle = 0;
    std::uint16_t current_framebuffer_height = 0;

    context.current_framebuffer = state.surface_cache.retrieve_framebuffer_handle(
        state, mem, color_surface_fin, ds_surface_fin, &current_color_attachment_handle, &current_ds_attachment_handle, &current_framebuffer_height);
    context.current_color_attachment = current_color_attachment_handle;
    context.current_ds_attachment = current_ds_attachment_handle;
    context.current_framebuffer_height = current_framebuffer_height;
    // with macroblock sync, each macroblock is written to memory before the next one is rendered
    const bool macroblock_sync = context.render_target && context.render_target->has_macroblock_sync;
    state.surface_cache.begin_scene(macroblock_sync ? Ptr<void>() : context.record.color_surface.data);
    context.self_sampling_indices.clear();
    context.self_sampling_mipmap_units = 0;

    glBindFramebuffer(GL_FRAMEBUFFER, context.current_framebuffer);

    if (state.surface_cache.support_srgb_decode) {
        if (color_surface_fin && color_surface_fin->gamma) {
            glEnable(GL_FRAMEBUFFER_SRGB);
        } else {
            glDisable(GL_FRAMEBUFFER_SRGB);
        }
    }

    const GLboolean scissor_enabled = glIsEnabled(GL_SCISSOR_TEST);
    if (scissor_enabled) {
        glDisable(GL_SCISSOR_TEST);
    }

    if (state.features.use_mask_bit)
        sync_mask(state, context, mem);

    context.state_cache.invalidate();
    // TODO: Take request to force load from given memory
    // Sync depth/stencil based on depth stencil surface.
    if (ds_surface_fin && !state.surface_cache.begin_depth_stencil_scene(*ds_surface_fin))
        context.record.depth_stencil_surface.force_load = 0;
    sync_depth_stencil_data(state, context.record);
    sync_depth_func(context, context.record.front_depth_func, true);
    sync_depth_func(context, context.record.back_depth_func, false);
    sync_depth_write_enable(context, context.record.front_depth_write_mode, true);
    sync_depth_write_enable(context, context.record.back_depth_write_mode, false);

    sync_stencil_func(context, context.record, true);
    sync_stencil_func(context, context.record, false);

    if (scissor_enabled) {
        glEnable(GL_SCISSOR_TEST);
    }
}

static std::map<SceGxmColorFormat, std::pair<GLenum, GLenum>> GXM_COLOR_FORMAT_TO_GL_FORMAT = {
    { SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, { GL_RGBA, GL_UNSIGNED_INT_8_8_8_8_REV } },
    { SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB, { GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV } },
    { SCE_GXM_COLOR_FORMAT_U8U8U8U8_RGBA, { GL_RGBA, GL_UNSIGNED_BYTE } },
    { SCE_GXM_COLOR_FORMAT_U4U4U4U4_ABGR, { GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4_REV } },
    { SCE_GXM_COLOR_FORMAT_U4U4U4U4_ARGB, { GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV } },
    { SCE_GXM_COLOR_FORMAT_U4U4U4U4_RGBA, { GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4 } },
    { SCE_GXM_COLOR_FORMAT_U4U4U4U4_BGRA, { GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4 } },
    { SCE_GXM_COLOR_FORMAT_U8U8U8_BGR, { GL_RGB, GL_UNSIGNED_BYTE } },
    { SCE_GXM_COLOR_FORMAT_U5U6U5_RGB, { GL_RGB, GL_UNSIGNED_SHORT_5_6_5 } },
    { SCE_GXM_COLOR_FORMAT_U8U8_AR, { GL_RG, GL_UNSIGNED_BYTE } },
    { SCE_GXM_COLOR_FORMAT_U8_A, { GL_ALPHA, GL_UNSIGNED_BYTE } },
    { SCE_GXM_COLOR_FORMAT_U8_R, { GL_RED, GL_UNSIGNED_BYTE } },
    { SCE_GXM_COLOR_FORMAT_U2F10F10F10_ABGR, { GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV } },
    { SCE_GXM_COLOR_FORMAT_U2U10U10U10_ABGR, { GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV } },
    { SCE_GXM_COLOR_FORMAT_U10U10U10U2_RGBA, { GL_BGRA, GL_UNSIGNED_INT_10_10_10_2 } },
    { SCE_GXM_COLOR_FORMAT_U10U10U10U2_BGRA, { GL_RGBA, GL_UNSIGNED_INT_10_10_10_2 } },
    { SCE_GXM_COLOR_FORMAT_F16_R, { GL_RED, GL_HALF_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F16F16_GR, { GL_RG, GL_HALF_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F16F16F16F16_ABGR, { GL_RGBA, GL_HALF_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F16F16F16F16_ARGB, { GL_BGRA, GL_HALF_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F32_R, { GL_RED, GL_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F32F32_GR, { GL_RG, GL_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_F11F11F10_RGB, { GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV } },
    { SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, { GL_RGB, GL_HALF_FLOAT } },
    { SCE_GXM_COLOR_FORMAT_SE5M9M9M9_RGB, { GL_BGR, GL_HALF_FLOAT } }
};

static bool format_need_temp_storage(const int multiplier, SceGxmColorSurface &surface, std::vector<std::uint8_t> &storage, const std::uint32_t width, const std::uint32_t height) {
    size_t needed_pixels;
    if (multiplier == 1) {
        needed_pixels = surface.strideInPixels * height;
    } else {
        // width and height is already upscaled
        needed_pixels = width * height;
    }

    if ((surface.colorFormat == SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR) || (surface.colorFormat == SCE_GXM_COLOR_FORMAT_SE5M9M9M9_RGB)) {
        storage.resize(needed_pixels * 3 * 2); // RGB and half float
        return true;
    }

    if (multiplier > 1) {
        storage.resize(needed_pixels * gxm::bits_per_pixel(gxm::get_base_format(surface.colorFormat)) >> 3);
        return true;
    }

    return false;
}

static void post_process_pixels_data(const int multiplier, std::uint32_t *pixels, std::uint8_t *source, std::uint32_t width, std::uint32_t height, const std::uint32_t stride,
    SceGxmColorSurface &surface) {
    uint8_t *curr_input = source;
    uint8_t *curr_output = reinterpret_cast<uint8_t *>(pixels);

    const bool is_U8U8U8_RGBA = surface.colorFormat == SCE_GXM_COLOR_FORMAT_U8U8U8U8_RGBA;
    const bool is_SE5M9M9M9 = (surface.colorFormat == SCE_GXM_COLOR_FORMAT_SE5M9M9M9_RGB) || (surface.colorFormat == SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR);

    if (multiplier > 1 || is_U8U8U8_RGBA || is_SE5M9M9M9) {
        const int bytes_per_output_pixel = (gxm::bits_per_pixel(gxm::get_base_format(surface.colorFormat)) + 7) >> 3;
        const int bytes_per_input_pixel = is_SE5M9M9M9 ? 6 : bytes_per_output_pixel;

        // A readback at the guest size packs its rows like the guest surface (GL_PACK_ROW_LENGTH is its stride),
        // an upscaled one packs them tightly and only one pixel of each multiplier x multiplier block is kept
        const size_t input_row_bytes = static_cast<size_t>(multiplier == 1 ? surface.strideInPixels : width) * bytes_per_input_pixel;
        const size_t output_row_bytes = static_cast<size_t>(surface.strideInPixels) * bytes_per_output_pixel;
        for (uint32_t row = 0; row < surface.height; row++) {
            curr_input = source + row * multiplier * input_row_bytes;
            curr_output = reinterpret_cast<uint8_t *>(pixels) + row * output_row_bytes;
            for (uint32_t col = 0; col < surface.width; col++) {
                if (!is_SE5M9M9M9) {
                    // without temporary storage the conversion is done in place
                    if (curr_output != curr_input)
                        memcpy(curr_output, curr_input, bytes_per_input_pixel);

                    if (is_U8U8U8_RGBA) {
                        std::swap(curr_output[0], curr_output[3]);
                        std::swap(curr_output[1], curr_output[2]);
                    }
                } else {
                    const uint16_t *temp_bytes = reinterpret_cast<uint16_t *>(curr_input);
                    uint32_t pixel = 0;
                    pixel |= static_cast<uint32_t>(temp_bytes[0] << 17) & (0x3FFF << 18); // Exp + 9 bits
                    pixel |= static_cast<uint32_t>(temp_bytes[1] << 8) & (0x1FF << 9);
                    pixel |= static_cast<uint32_t>(temp_bytes[2] >> 1) & (0x1FF << 0);
                    *reinterpret_cast<uint32_t *>(curr_output) = pixel;
                }

                curr_output += bytes_per_output_pixel;
                curr_input += bytes_per_input_pixel * multiplier;
            }
        }

        width /= multiplier;
        height /= multiplier;
    }

    if (surface.surfaceType == SCE_GXM_COLOR_SURFACE_TILED) {
        const SceGxmColorBaseFormat base_format = gxm::get_base_format(surface.colorFormat);
        const size_t bpp = gxm::bits_per_pixel(base_format);
        const size_t bytes_per_pixel = (bpp + 7) >> 3;
        std::vector<uint8_t> buffer;

        buffer.resize(((width + 31) / 32) * ((height + 31) / 32) * 1024 * bytes_per_pixel);
        for (uint32_t j = 0; j < height; j++) {
            for (uint32_t hori_tile = 0; hori_tile < (width >> 5); hori_tile++) {
                const size_t tile_position = hori_tile + (j >> 5) * ((width + 31) >> 5);
                const size_t first_pixel_offset_in_tile = (tile_position << 10) + (j & 31) * 32;
                const size_t first_pixel_offset_in_linear = (j * stride) + hori_tile * 32;

                memcpy(buffer.data() + first_pixel_offset_in_tile * bytes_per_pixel,
                    reinterpret_cast<const char *>(pixels) + first_pixel_offset_in_linear * bytes_per_pixel, 32 * bytes_per_pixel);
            }
        }
        memcpy(pixels, buffer.data(), buffer.size());
    }
}

void lookup_and_get_surface_data(GLState &renderer, MemState &mem, SceGxmColorSurface &surface) {
    std::uint32_t swizzle = 0;

    GLint tex_handle = static_cast<GLint>(renderer.surface_cache.retrieve_color_surface_texture_handle(renderer, static_cast<std::uint16_t>(surface.width),
        static_cast<std::uint16_t>(surface.height), surface.strideInPixels,
        gxm::get_base_format(surface.colorFormat), surface.data, SurfaceTextureRetrievePurpose::READING, swizzle));

    if (tex_handle == 0) {
        return;
    }

    SceGxmColorFormat format = surface.colorFormat;
    uint32_t width = surface.width;
    uint32_t height = surface.height;
    size_t buffer_size;

    if (renderer.res_multiplier == 1) {
        glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(surface.strideInPixels));
        buffer_size = gxm::get_stride_in_bytes(surface.colorFormat, surface.strideInPixels) * height;
    } else {
        width *= renderer.res_multiplier;
        height *= renderer.res_multiplier;
        glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(width));
        buffer_size = gxm::get_stride_in_bytes(surface.colorFormat, width) * height;
    }

    auto format_gl = GXM_COLOR_FORMAT_TO_GL_FORMAT.find(format);
    if (format_gl == GXM_COLOR_FORMAT_TO_GL_FORMAT.end()) {
        LOG_ERROR("Color format not implemented: {}, report this to developer", fmt::underlying(format));
        return;
    }

    std::uint32_t *pixels = surface.data.cast<std::uint32_t>().get(mem);
    std::uint8_t *temp_store = reinterpret_cast<std::uint8_t *>(pixels);
    if (!pixels) {
        return;
    }

    std::vector<std::uint8_t> storage_v;
    if (format_need_temp_storage(static_cast<int>(renderer.res_multiplier), surface, storage_v, width, height)) {
        temp_store = storage_v.data();
        buffer_size = storage_v.size();
    }

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);

    GLenum gl_format = format_gl->second.first;
    GLenum gl_type = format_gl->second.second;
    if (renderer.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format)) {
        gl_format = color::get_raw_store_upload_format_type(base_format);
        gl_type = color::get_raw_store_upload_data_type(base_format);
    }

    if (renderer.features.support_get_texture_sub_image) {
        glGetTextureSubImage(tex_handle, 0, 0, 0, 0, width, height, 1, gl_format, gl_type, buffer_size, temp_store);
    } else {
        GLint last_texture = 0;

        glGetIntegerv(GL_TEXTURE_BINDING_2D, &last_texture);
        glBindTexture(GL_TEXTURE_2D, tex_handle);
        glGetTexImage(GL_TEXTURE_2D, 0, gl_format, gl_type, temp_store);
        glBindTexture(GL_TEXTURE_2D, last_texture);
    }

    post_process_pixels_data(static_cast<int>(renderer.res_multiplier), pixels, temp_store, width, height, surface.strideInPixels, surface);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
}

void queue_surface_data(GLState &renderer, GLContext &context, MemState &mem, SceGxmColorSurface &surface, const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification, bool watch_reads) {
    R_PROFILE(__func__);

    SceGxmColorFormat format = surface.colorFormat;
    uint32_t width = surface.width;
    uint32_t height = surface.height;

    auto format_gl = GXM_COLOR_FORMAT_TO_GL_FORMAT.find(format);
    if (!surface.data || format_gl == GXM_COLOR_FORMAT_TO_GL_FORMAT.end()) {
        if (surface.data)
            LOG_ERROR("Color format not implemented: {}, report this to developer", fmt::underlying(format));
        if (!renderer.defer_notifications(vertex_notification, fragment_notification))
            signal_notifications(renderer, mem, vertex_notification, fragment_notification);
        return;
    }

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
    const bool read_raw = renderer.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format);

    // read what is stored, without converting from sRGB in the downscale blit
    const GLboolean srgb_enabled = renderer.surface_cache.support_srgb_decode && glIsEnabled(GL_FRAMEBUFFER_SRGB);
    if (srgb_enabled)
        glDisable(GL_FRAMEBUFFER_SRGB);

    int multiplier = static_cast<int>(renderer.res_multiplier);
    GLint previous_read_framebuffer = 0;
    bool raw_downscaled = false;
    if (multiplier > 1) {
        // shrink on the GPU so that only the guest-sized image is read back
        const GLenum internal_format = read_raw ? color::get_raw_store_internal_type(base_format) : color::translate_internal_format(base_format);
        const GLuint downscaled = renderer.get_downscale_framebuffer(width, height, internal_format);
        GLint previous_draw_framebuffer = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        if (read_raw) {
            // the framebuffer of the scene may draw to a float view of the raw storage, blit the storage itself
            if (!renderer.raw_readback_framebuffer)
                glGenFramebuffers(1, &renderer.raw_readback_framebuffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, renderer.raw_readback_framebuffer);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, context.current_color_attachment, 0);
            raw_downscaled = true;
        }
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, downscaled);
        glBlitFramebuffer(0, 0, width * multiplier, height * multiplier, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, downscaled);
        multiplier = 1;
    }

    if (multiplier == 1) {
        glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(surface.strideInPixels));
    } else {
        width *= multiplier;
        height *= multiplier;
        glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(width));
    }

    std::vector<std::uint8_t> &storage_v = renderer.readback_scratch;
    const bool use_temp = format_need_temp_storage(multiplier, surface, storage_v, width, height);
    const size_t guest_size = gxm::get_stride_in_bytes(format, surface.strideInPixels) * surface.height;
    const size_t size = use_temp ? storage_v.size() : guest_size;

    ReadbackBuffer buffer{};
    // take the smallest buffer that fits
    auto reusable = renderer.free_readback_buffers.end();
    for (auto it = renderer.free_readback_buffers.begin(); it != renderer.free_readback_buffers.end(); ++it) {
        if (it->capacity >= size && (reusable == renderer.free_readback_buffers.end() || it->capacity < reusable->capacity))
            reusable = it;
    }
    if (reusable != renderer.free_readback_buffers.end()) {
        buffer = *reusable;
        renderer.free_readback_buffers.erase(reusable);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer.pbo);
    } else {
        glGenBuffers(1, &buffer.pbo);
        buffer.capacity = size;
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer.pbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(size), nullptr, GL_STREAM_READ);
    }

    if (raw_downscaled) {
        glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), color::get_raw_store_upload_format_type(base_format),
            color::get_raw_store_upload_data_type(base_format), nullptr);
    } else if (read_raw) {
        // we can't get the content of raw textures with glReadPixels
        const GLenum raw_format = color::get_raw_store_upload_format_type(base_format);
        const GLenum raw_type = color::get_raw_store_upload_data_type(base_format);
        if (renderer.features.support_get_texture_sub_image) {
            // the cached texture can be bigger than the surface
            glGetTextureSubImage(context.current_color_attachment, 0, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1,
                raw_format, raw_type, static_cast<GLsizei>(size), nullptr);
        } else {
            // only the requested rectangle of the integer storage, OpenGL ES has no glGetTexImage
            if (!renderer.raw_readback_framebuffer)
                glGenFramebuffers(1, &renderer.raw_readback_framebuffer);
            GLint last_read_framebuffer = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &last_read_framebuffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, renderer.raw_readback_framebuffer);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, context.current_color_attachment, 0);
            glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), raw_format, raw_type, nullptr);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, last_read_framebuffer);
        }
    } else {
        glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), format_gl->second.first, format_gl->second.second, nullptr);
    }
    if (srgb_enabled)
        glEnable(GL_FRAMEBUFFER_SRGB);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    if (previous_read_framebuffer)
        glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_framebuffer);

    renderer.pending_readbacks.push_back({ buffer.pbo, buffer.capacity, size, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), surface, width, height, multiplier, use_temp,
        surface.data.address(), static_cast<Address>(surface.data.address() + guest_size), vertex_notification, fragment_notification, {}, watch_reads });
}

static void watch_cpu_reads(GLState &renderer, MemState &mem, const SceGxmColorSurface &surface) {
    const Address begin = surface.data.address();
    const Address end = begin + static_cast<Address>(gxm::get_stride_in_bytes(surface.colorFormat, surface.strideInPixels) * surface.height);
    // the partial pages at both ends are watched too, an access outside the surface only drops the watch
    Address protect_begin = align_down(begin, mem.host_page_size);
    const Address protect_end = align(end, mem.host_page_size);

    const std::shared_ptr<CpuReadWatch> watch = renderer.cpu_read_watch;
    {
        const std::lock_guard<std::mutex> lock(watch->mutex);
        const auto [it, inserted] = watch->watched.try_emplace(begin, CpuReadWatch::Range{ protect_end, end });
        if (!inserted) {
            CpuReadWatch::Range &range = it->second;
            range.surface_end = end;
            if (range.end < protect_end) {
                // a surface that grew is also watched past its previous end
                protect_begin = range.end;
                range.end = protect_end;
            } else if (++range.scenes < 3600) {
                return;
            } else {
                // memory freed and allocated again is no longer protected
                range.scenes = 0;
            }
        }
    }

    // the callback runs with the protect mutex held, so the watch mutex must not be held here
    add_protect(mem, protect_begin, protect_end - protect_begin, MemPerm::None, [watch, begin, end](Address addr, bool write) {
        const std::lock_guard<std::mutex> lock(watch->mutex);
        // the surface may have shrunk since the pages were protected
        Address surface_end = end;
        if (const auto it = watch->watched.find(begin); it != watch->watched.end()) {
            surface_end = it->second.surface_end;
            watch->watched.erase(it);
        }
        if (!write && addr >= begin && addr < surface_end)
            watch->read[begin] = 0;
        else if (addr < begin || addr >= surface_end)
            // the watch is gone until the next readback, the CPU may read the surface meanwhile
            watch->unwatched.insert(begin);
        return true;
    });
}

// without surface sync, only the surfaces the CPU recently read are read back
bool is_surface_read_by_cpu(GLState &renderer, MemState &mem, const SceGxmColorSurface &surface) {
    const Address begin = surface.data.address();
    if (!begin || surface.surfaceType != SCE_GXM_COLOR_SURFACE_LINEAR || !GXM_COLOR_FORMAT_TO_GL_FORMAT.contains(surface.colorFormat))
        return false;

    {
        const std::lock_guard<std::mutex> lock(renderer.cpu_read_watch->mutex);
        if (renderer.cpu_read_watch->unwatched.erase(begin))
            return true;
        // the memory may hold something else later, so stop once the CPU no longer reads the readbacks
        const auto it = renderer.cpu_read_watch->read.find(begin);
        if (it != renderer.cpu_read_watch->read.end()) {
            if (it->second++ < 8)
                return true;
            renderer.cpu_read_watch->read.erase(it);
        }
    }

    watch_cpu_reads(renderer, mem, surface);
    return false;
}

// enough for a few full-screen surfaces at a high resolution multiplier
static constexpr size_t MAX_FREE_READBACK_BYTES = 128 * 1024 * 1024;

GLuint GLState::get_downscale_framebuffer(uint32_t width, uint32_t height, GLenum internal_format) {
    for (const DownscaleTarget &target : downscale_targets) {
        if (target.width == width && target.height == height && target.internal_format == internal_format)
            return target.framebuffer;
    }

    DownscaleTarget target{ width, height, internal_format };
    glGenTextures(1, &target.texture);
    glBindTexture(GL_TEXTURE_2D, target.texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glBindTexture(GL_TEXTURE_2D, 0);

    GLint previous_draw_framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGenFramebuffers(1, &target.framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target.framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);

    downscale_targets.push_back(target);
    return target.framebuffer;
}

void GLState::complete_readbacks(MemState &mem, bool wait) {
    while (!pending_readbacks.empty()) {
        PendingReadback &readback = pending_readbacks.front();

        if (readback.fence) {
            GLenum result = glClientWaitSync(readback.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (result == GL_TIMEOUT_EXPIRED) {
                if (!wait)
                    return;
                do {
                    result = glClientWaitSync(readback.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1'000'000'000);
                } while (result == GL_TIMEOUT_EXPIRED);
            }
            glDeleteSync(readback.fence);
        }

        if (!readback.visibility.empty()) {
            // same results as the Vulkan reduction: samples are summed with INCREMENT, SET only writes 1 when visible
            std::map<Address, uint32_t> results;
            for (const auto &query : readback.visibility) {
                // a draw dropped while its program was compiling is counted as visible
                GLuint samples = 1;
                if (query.query) {
                    glGetQueryObjectuiv(query.query, GL_QUERY_RESULT, &samples);
                    free_visibility_queries.push_back(query.query);
                }
                uint32_t &result = results[query.slot.address()];
                if (query.increment)
                    result += samples;
                else if (samples != 0)
                    result = 1;
            }
            for (const auto &[address, result] : results)
                *Ptr<uint32_t>(address).get(mem) = result;
        }

        if (!readback.pbo) {
            const SceGxmNotification vertex_notification = readback.vertex_notification;
            const SceGxmNotification fragment_notification = readback.fragment_notification;
            pending_readbacks.pop_front();
            signal_notifications(*this, mem, vertex_notification, fragment_notification);
            continue;
        }

        SceGxmColorSurface &surface = readback.surface;
        uint32_t *pixels = surface.data.cast<uint32_t>().get(mem);

        glBindBuffer(GL_PIXEL_PACK_BUFFER, readback.pbo);
        const auto *mapped = static_cast<const uint8_t *>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(readback.size), GL_MAP_READ_BIT));
        // the mapping can fail (out of memory), read the buffer back with a copy instead of leaving the guest surface stale
        std::vector<uint8_t> fallback;
        const uint8_t *source = mapped;
        if (!mapped) {
            LOG_ERROR_ONCE("Mapping a surface readback buffer failed, copying it instead");
            // drop the error of the mapping so that only the copy is checked
            while (glGetError() != GL_NO_ERROR) {
            }
            // OpenGL ES does not have it
            if (glGetBufferSubData) {
                fallback.resize(readback.size);
                glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(readback.size), fallback.data());
                if (glGetError() == GL_NO_ERROR)
                    source = fallback.data();
            }
            if (!source)
                LOG_ERROR("Could not read back a surface, the guest surface at {} is left unchanged", fmt::ptr(pixels));
        }
        if (source && pixels) {
            texture_cache.invalidate_hashes();
            if (readback.use_temp) {
                readback_scratch.resize(readback.size);
                std::memcpy(readback_scratch.data(), source, readback.size);
                post_process_pixels_data(readback.multiplier, pixels, readback_scratch.data(), readback.width, readback.height, surface.strideInPixels, surface);
            } else {
                // only the visible part of each line is written, like glReadPixels would
                const size_t stride = gxm::get_stride_in_bytes(surface.colorFormat, surface.strideInPixels);
                const size_t line = gxm::get_stride_in_bytes(surface.colorFormat, surface.width);
                auto *dst = reinterpret_cast<uint8_t *>(pixels);
                if (line == stride) {
                    std::memcpy(dst, source, stride * surface.height);
                } else {
                    for (uint32_t y = 0; y < surface.height; y++)
                        std::memcpy(dst + y * stride, source + y * stride, line);
                }
                post_process_pixels_data(readback.multiplier, pixels, reinterpret_cast<uint8_t *>(pixels), readback.width, readback.height, surface.strideInPixels, surface);
            }
        }
        if (readback.watch_reads && std::none_of(pending_readbacks.begin() + 1, pending_readbacks.end(), [&](const PendingReadback &next) { return next.watch_reads && next.begin == readback.begin; }))
            watch_cpu_reads(*this, mem, surface);
        if (mapped)
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        size_t free_bytes = 0;
        for (const ReadbackBuffer &buffer : free_readback_buffers)
            free_bytes += buffer.capacity;
        if (free_bytes + readback.capacity <= MAX_FREE_READBACK_BYTES)
            free_readback_buffers.push_back({ readback.pbo, readback.capacity });
        else
            glDeleteBuffers(1, &readback.pbo);
        const SceGxmNotification vertex_notification = readback.vertex_notification;
        const SceGxmNotification fragment_notification = readback.fragment_notification;
        pending_readbacks.pop_front();

        signal_notifications(*this, mem, vertex_notification, fragment_notification);
    }
}

bool GLState::defer_notifications(const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification) {
    if (pending_readbacks.empty())
        return false;

    PendingReadback &last = pending_readbacks.back();
    if (!last.vertex_notification.address && !last.fragment_notification.address) {
        last.vertex_notification = vertex_notification;
        last.fragment_notification = fragment_notification;
    } else {
        PendingReadback readback{};
        readback.vertex_notification = vertex_notification;
        readback.fragment_notification = fragment_notification;
        pending_readbacks.push_back(std::move(readback));
    }
    return true;
}

void GLState::queue_visibility_results(GLContext &context) {
    if (context.visibility_queries.empty())
        return;

    PendingReadback readback{};
    readback.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    readback.visibility = std::move(context.visibility_queries);
    context.visibility_queries.clear();
    // a texture over the slots waits for the results
    readback.begin = UINT32_MAX;
    for (const auto &query : readback.visibility) {
        readback.begin = std::min(readback.begin, query.slot.address());
        readback.end = std::max<Address>(readback.end, query.slot.address() + sizeof(uint32_t));
    }
    pending_readbacks.push_back(std::move(readback));
}

void GLState::complete_readbacks_overlapping(MemState &mem, Address begin, Address end) {
    for (const PendingReadback &readback : pending_readbacks) {
        if (readback.begin < end && begin < readback.end) {
            complete_readbacks(mem, true);
            return;
        }
    }
}

void GLState::render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) {
    should_display = false;

    // the screen is presented as stored, without encoding to sRGB
    struct SrgbWriteGuard {
        const GLboolean enabled = glIsEnabled(GL_FRAMEBUFFER_SRGB);
        SrgbWriteGuard() { glDisable(GL_FRAMEBUFFER_SRGB); }
        ~SrgbWriteGuard() {
            if (enabled)
                glEnable(GL_FRAMEBUFFER_SRGB);
        }
    } srgb_write_guard;

    if (display.power_display_off.load(std::memory_order_acquire)) {
        auto *frame_host = this->frame;
        const int width = frame_host->drawable_width();
        const int height = frame_host->drawable_height();
        if (width > 0 && height > 0) {
            const GLuint default_fbo = frame_host->default_fbo();
            GLboolean previous_scissor = glIsEnabled(GL_SCISSOR_TEST);
            GLboolean previous_color_mask[4]{};
            GLfloat previous_clear_color[4]{};
            glGetBooleanv(GL_COLOR_WRITEMASK, previous_color_mask);
            glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);
            glBindFramebuffer(GL_FRAMEBUFFER, default_fbo);
            glViewport(0, 0, width, height);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glClearColor(previous_clear_color[0], previous_clear_color[1], previous_clear_color[2], previous_clear_color[3]);
            glColorMask(previous_color_mask[0], previous_color_mask[1], previous_color_mask[2], previous_color_mask[3]);
            if (previous_scissor)
                glEnable(GL_SCISSOR_TEST);
            should_display = true;
        }
        return;
    }

    DisplayFrameInfo display_frame;
    DisplayFrameInfo background_frame;
    DisplayMergeConfig merge_config;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        display_frame = display.next_rendered_frame;
        background_frame = display.background_frame;
        merge_config = display.merge_configs[0];
    }

    const bool has_overlays = overlay_manager && overlay_manager->has_visible();
    if (!display_frame.base && !background_frame.software_pixels && !has_overlays)
        return;

    auto *frame_host = this->frame;
    const GLuint default_fbo = frame_host->default_fbo();
    const int fb_w = frame_host->drawable_width();
    const int fb_h = frame_host->drawable_height();
    const DisplayRect rect = display_rect(display_aspect_ratio(display_frame.image_size.x, display_frame.image_size.y), fb_w, fb_h);
    SceFVector2 vp_pos = { rect.x, rect.y };
    SceFVector2 vp_size = { rect.w, rect.h };

    // store viewport for touch
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        display.viewport_drawable_w = fb_w;
        display.viewport_drawable_h = fb_h;
        display.viewport_x = vp_pos.x;
        display.viewport_y = vp_pos.y;
        display.viewport_w = vp_size.x;
        display.viewport_h = vp_size.y;
        display.viewport_frame_size = display_frame.image_size;
    }

    if (display_frame.base || background_frame.software_pixels) {
        // Check if the surface exists
        float uvs[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        bool need_uv = true;

        SceFVector2 texture_size;
        SceGxmColorFormat surface_format;

        uint64_t surface_handle = 0;
        if (display_frame.base && !display_frame.software_pixels)
            surface_handle = surface_cache.sourcing_color_surface_for_presentation(
                display_frame.base, display_frame.image_size.x, display_frame.image_size.y, display_frame.pitch, uvs, this->res_multiplier, texture_size, surface_format);

        GLint last_texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &last_texture);

        if (display_frame.base && !surface_handle) {
            // Fallback to a manual upload (likely a black !!!)
            need_uv = false;
            glBindTexture(GL_TEXTURE_2D, screen_renderer.get_resident_texture());

            // Maybe a victim of surface locking (early from client GXM) when no frame yet renders!
            const void *pixels = display_frame.software_pixels ? display_frame.software_pixels->data() : display_frame.base.cast<void>().get(mem);

            glPixelStorei(GL_UNPACK_ROW_LENGTH, display_frame.software_pixels ? display_frame.image_size.x : display_frame.pitch);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, display_frame.image_size.x, display_frame.image_size.y, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

            texture_size.x = static_cast<float>(display_frame.image_size.x);
            texture_size.y = static_cast<float>(display_frame.image_size.y);

            surface_handle = screen_renderer.get_resident_texture();
        } else if (surface_handle) {
            // read the surface back in the A8B8G8R8 order of the display, as when it is sampled as a texture
            const GLint *surface_swizzle = color::translate_swizzle(surface_format);
            GLint display_swizzle[4];
            for (int i = 0; i < 4; i++) {
                display_swizzle[i] = GL_ZERO;
                for (int j = 0; j < 4; j++) {
                    if (surface_swizzle[j] == GL_RED + i)
                        display_swizzle[i] = GL_RED + j;
                }
            }

            glBindTexture(GL_TEXTURE_2D, surface_handle);
#ifdef __ANDROID__
            for (int i = 0; i < 4; i++) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R + i, display_swizzle[i]);
            }
#else
            glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, display_swizzle);
#endif
        }

        if (background_frame.software_pixels) {
            const GLuint background_texture = screen_renderer.get_background_texture();
            glBindTexture(GL_TEXTURE_2D, background_texture);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, background_frame.image_size.x);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, background_frame.image_size.x, background_frame.image_size.y,
                0, GL_RGBA, GL_UNSIGNED_BYTE, background_frame.software_pixels->data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            const SceFVector2 background_size = { static_cast<float>(background_frame.image_size.x), static_cast<float>(background_frame.image_size.y) };
            glBindTexture(GL_TEXTURE_2D, last_texture);
            screen_renderer.render(vp_pos, vp_size, nullptr, background_texture, background_size, default_fbo,
                static_cast<GLuint>(surface_handle), need_uv ? uvs : nullptr, merge_config.alpha / 256.0f);
        } else {
            glBindTexture(GL_TEXTURE_2D, last_texture);
            screen_renderer.render(vp_pos, vp_size, need_uv ? uvs : nullptr, static_cast<GLuint>(surface_handle), texture_size, default_fbo);
        }
    }

    update_overlays();
    if (overlay_manager && overlay_manager->has_visible()) {
        overlay_renderer.render(*overlay_manager,
            vp_pos.x, vp_pos.y, vp_size.x, vp_size.y,
            fb_w, fb_h, default_fbo);
    }

    if (shaders_cache_hashs_dirty) {
        save_shaders_cache_hashs(*this, shaders_cache_hashs);
        shaders_cache_hashs_dirty = false;
    }

    if (last_scene_context)
        last_scene_context->invalidate_host_bindings();
    if (context)
        reinterpret_cast<GLContext *>(context)->invalidate_host_bindings();
}

void GLState::swap_window() {
    const int pending_vsync = this->pending_vsync.exchange(-1, std::memory_order_relaxed);
    if (pending_vsync >= 0 && !frame->set_vsync(pending_vsync != 0))
        LOG_WARN("Failed to update OpenGL swap interval");

    frame->swap_buffers();
}

bool GLState::set_current() {
    if (context_is_current && (frame->drawable_width() <= 0 || frame->drawable_height() <= 0))
        done_current();

    if (context_is_current)
        return true;

    if (!frame->make_current()) {
        LOG_ERROR("set_current failed");
        context_is_current = false;
        return false;
    }

    context_is_current = true;
    return true;
}

void GLState::done_current() {
    frame->done_current();
    context_is_current = false;
}

std::vector<uint32_t> GLState::dump_frame(DisplayState &display, uint32_t &width, uint32_t &height, bool include_background) {
    const std::thread::id render_id = render_thread_id.load();
    if (render_id != std::this_thread::get_id()) {
        // no render loop is running, so nothing would serve the request
        if (render_id == std::thread::id())
            return {};

        // screenshots are requested from the UI thread, which has no GL context
        struct Result {
            std::vector<uint32_t> frame;
            uint32_t width = 0;
            uint32_t height = 0;
        };
        auto promise = std::make_shared<std::promise<Result>>();
        auto future = promise->get_future();
        {
            std::lock_guard<std::mutex> guard(render_tasks_mutex);
            render_tasks.push_back([this, &display, promise, include_background] {
                Result result;
                result.frame = dump_frame(display, result.width, result.height, include_background);
                promise->set_value(std::move(result));
            });
            render_tasks_pending = true;
        }
        if (future.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
            return {};
        Result result = future.get();
        width = result.width;
        height = result.height;
        return std::move(result.frame);
    }

    DisplayFrameInfo frame;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = include_background && display.background_frame.software_pixels ? display.background_frame : display.next_rendered_frame;
    }

    if (frame.software_pixels) {
        width = static_cast<uint32_t>(frame.image_size.x);
        height = static_cast<uint32_t>(frame.image_size.y);
        std::vector<uint32_t> pixels(frame.software_pixels->size() / sizeof(uint32_t));
        std::memcpy(pixels.data(), frame.software_pixels->data(), frame.software_pixels->size());
        return pixels;
    }
    width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
    height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);
    return surface_cache.dump_frame(frame.base, width, height, frame.pitch, res_multiplier, features.support_get_texture_sub_image);
}

int GLState::get_supported_filters() {
    return static_cast<int>(Filter::NEAREST) | static_cast<int>(Filter::BILINEAR)
        | static_cast<int>(Filter::BICUBIC) | static_cast<int>(Filter::FXAA) | static_cast<int>(Filter::SMAA) | static_cast<int>(Filter::FSR);
}

void GLState::set_screen_filter(const std::string_view &filter) {
    if (filter == "Nearest")
        screen_renderer.set_filter(ScreenFilter::NEAREST);
    else if (filter == "FXAA")
        screen_renderer.set_filter(ScreenFilter::FXAA);
    else if (filter == "SMAA")
        screen_renderer.set_filter(ScreenFilter::SMAA);
    else if (filter == "FSR")
        screen_renderer.set_filter(ScreenFilter::FSR);
    else if (filter == "Bicubic")
        screen_renderer.set_filter(ScreenFilter::BICUBIC);
    else
        screen_renderer.set_filter(ScreenFilter::BILINEAR);
}

int GLState::get_max_anisotropic_filtering() {
    float max_aniso;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &max_aniso);
    return static_cast<int>(max_aniso);
}

void GLState::set_async_compilation(bool enable) {
    async_compilation_requested = enable;
}

void GLState::apply_async_compilation() {
    const bool enable = async_compilation_requested;
    if (enable == use_async_compilation)
        return;

    use_async_compilation = enable;
    defer_gl_status_checks = enable && support_parallel_shader_compile;

    if (enable) {
        start_shader_translate_threads();
    } else {
        stop_shader_translate_threads();
    }

    LOG_INFO("Asynchronous shader compilation is now {}", enable ? "enabled" : "disabled");
}

bool is_amd_driver() {
    const auto contains = [](const GLubyte *text, std::string_view part) {
        return text && std::string_view(reinterpret_cast<const char *>(text)).find(part) != std::string_view::npos;
    };
    const GLubyte *vendor = glGetString(GL_VENDOR);
    const GLubyte *renderer = glGetString(GL_RENDERER);
    return contains(vendor, "ATI") || contains(vendor, "AMD") || contains(renderer, "AMD") || contains(renderer, "Radeon");
}

CompileWorker *GLState::get_compile_worker() {
    if (!compile_worker && !compile_worker_unavailable) {
        // Only the AMD driver is known to link on the thread that polls the result and to
        // reuse a program linked in another context, so other drivers keep the plain path
        if (is_amd_driver())
            compile_worker = CompileWorker::create();
        compile_worker_unavailable = !compile_worker;
    }
    return compile_worker.get();
}

void GLState::start_shader_translate_threads() {
    std::lock_guard<std::mutex> lifecycle(shader_translate_lifecycle_mutex);
    if (!shader_translate_threads.empty())
        return;

    const int nb_logical_threads = SDL_GetNumLogicalCPUCores();
    // same heuristic as the vulkan pipeline cache
    int nb_threads;
    if (nb_logical_threads > 12)
        nb_threads = 6;
    else if (nb_logical_threads > 8)
        nb_threads = 4;
    else if (nb_logical_threads >= 8)
        nb_threads = 3;
    else if (nb_logical_threads >= 6)
        nb_threads = 2;
    else
        nb_threads = 1;

    {
        std::lock_guard<std::mutex> guard(shader_translate_queue_mutex);
        shader_translate_abort = false;
    }

    LOG_INFO("Translating shaders on {} worker threads", nb_threads);

    shader_translate_threads.reserve(nb_threads);
    for (int i = 0; i < nb_threads; i++)
        shader_translate_threads.emplace_back(&GLState::shader_translate_thread, this);
}

void GLState::stop_shader_translate_threads() {
    std::lock_guard<std::mutex> lifecycle(shader_translate_lifecycle_mutex);
    if (shader_translate_threads.empty())
        return;

    std::deque<ShaderTranslateRequest *> dropped;
    {
        std::lock_guard<std::mutex> guard(shader_translate_queue_mutex);
        shader_translate_abort = true;
        dropped.swap(shader_translate_queue);
    }
    shader_translate_queue_cond.notify_all();

    for (auto &thread : shader_translate_threads) {
        if (thread.joinable())
            thread.join();
    }
    shader_translate_threads.clear();

    // Requests that never made it to a worker still hold a reference on their program.
    for (ShaderTranslateRequest *request : dropped) {
        request->target->status.store(ShaderStatus::Failed, std::memory_order_release);
        request->refcount->fetch_sub(1, std::memory_order_release);
        delete request;
    }

    // Anything left translating will never complete, so drop it. The shaders are simply
    // translated again, synchronously this time.
    std::lock_guard<std::mutex> guard(shader_translations_mutex);
    for (auto it = shader_translations.begin(); it != shader_translations.end();) {
        if (it->second->status.load(std::memory_order_acquire) != ShaderStatus::Ready)
            it = shader_translations.erase(it);
        else
            ++it;
    }
}

void GLState::enqueue_shader_translation(ShaderTranslateRequest *request) {
    {
        std::lock_guard<std::mutex> guard(shader_translate_queue_mutex);
        if (shader_translate_abort) {
            // The workers are gone, so this request would hold its reference for good
            request->target->status.store(ShaderStatus::Failed, std::memory_order_release);
            request->refcount->fetch_sub(1, std::memory_order_release);
            delete request;
            return;
        }
        shader_translate_queue.push_back(request);
    }
    shader_translate_queue_cond.notify_one();
}

void GLState::set_anisotropic_filtering(int anisotropic_filtering) {
    texture_cache.anisotropic_filtering = anisotropic_filtering;
}

int GLState::get_max_2d_texture_width() {
    GLint max_texture_size;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_size);
    return static_cast<int>(max_texture_size);
}

std::string_view GLState::get_gpu_name() {
    const char *gl_renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    gl_renderer = gl_renderer ? gl_renderer : "Unknown";
    return gl_renderer;
}

void GLState::precompile_shader(const ShadersHash &hash, const Config &cfg) {
    pre_compile_programs(*this, { hash }, cfg.spirv_shader, nullptr);
}

void GLState::precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &cfg, const PrecompileProgress &on_progress) {
    pre_compile_programs(*this, hashes, cfg.spirv_shader, on_progress);
}

void GLState::preclose_action() {
    // The workers do not touch GL, but they hold references on guest programs
    // that are about to go away.
    stop_shader_translate_threads();
}

void GLState::cleanup(const bool preserve_frontend) {
    stop_shader_translate_threads();

    if (shaders_cache_hashs_dirty) {
        save_shaders_cache_hashs(*this, shaders_cache_hashs);
        shaders_cache_hashs_dirty = false;
    }

    set_current();

    context = nullptr;
    last_scene_context = nullptr;

    {
        std::lock_guard<std::mutex> guard(shader_translations_mutex);
        shader_translations.clear();
    }

    compile_worker = nullptr;
    compile_worker_unavailable = false;
    worker_programs.clear();
    shader_sources[0].clear();
    shader_sources[1].clear();
    pending_programs.clear();
    program_cache.clear();
    fragment_shader_cache.clear();
    vertex_shader_cache.clear();

    texture_cache.cleanup();

    surface_cache.cleanup();

    for (const PendingReadback &readback : pending_readbacks) {
        if (readback.fence)
            glDeleteSync(readback.fence);
        if (readback.pbo)
            glDeleteBuffers(1, &readback.pbo);
        for (const auto &query : readback.visibility) {
            if (query.query)
                glDeleteQueries(1, &query.query);
        }
    }
    pending_readbacks.clear();
    if (!free_visibility_queries.empty())
        glDeleteQueries(static_cast<GLsizei>(free_visibility_queries.size()), free_visibility_queries.data());
    free_visibility_queries.clear();
    for (const ReadbackBuffer &buffer : free_readback_buffers)
        glDeleteBuffers(1, &buffer.pbo);
    free_readback_buffers.clear();
    for (const DownscaleTarget &target : downscale_targets) {
        glDeleteFramebuffers(1, &target.framebuffer);
        glDeleteTextures(1, &target.texture);
    }
    downscale_targets.clear();
    if (raw_readback_framebuffer) {
        glDeleteFramebuffers(1, &raw_readback_framebuffer);
        raw_readback_framebuffer = 0;
    }

    if (!preserve_frontend) {
        screen_renderer.destroy();
        overlay_renderer.destroy();
    }

    gxp_ptr_map.clear();
    shaders_cache_hashs.clear();
    command_buffer_queue.reset();
    last_scene_id = 0;
    shaders_count_compiled = 0;
    programs_count_pre_compiled = 0;
    should_display = false;
    render_abort = false;
    use_async_compilation = false;
    defer_gl_status_checks = false;
    precompile_queue.clear();
    precompile_requested = false;
    precompile_complete.store(false, std::memory_order_relaxed);
    precompile_progress = 0;
    precompile_total = 0;

    if (context_is_current)
        done_current();

    if (!preserve_frontend)
        frame = nullptr;
}

} // namespace renderer::gl

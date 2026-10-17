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
#include <mutex>
#include <optional>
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
    for (const VisibilityQuery &query : visibility_queries) {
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
    bool support_buffer_storage_es = false;
    std::unordered_map<std::string, bool *> check_extensions = {
        { "GL_ARB_fragment_shader_interlock", &gl_state.features.support_shader_interlock },
        { "GL_ARB_texture_barrier", &gl_state.features.support_texture_barrier },
        { "GL_EXT_shader_framebuffer_fetch", &gl_state.features.direct_fragcolor },
        { "GL_ARB_gl_spirv", &gl_state.features.spirv_shader },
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
        { "GL_EXT_buffer_storage", &support_buffer_storage_es },
    };

    for (int i = 0; i < total_extensions; i++) {
        const std::string extension = reinterpret_cast<const GLchar *>(glGetStringi(GL_EXTENSIONS, i));
        auto find_result = check_extensions.find(extension);

        if (find_result != check_extensions.end()) {
            *find_result->second = true;
            check_extensions.erase(find_result);
        }
    }

    // glad doesn't load the function of the extension for OpenGL ES
    if (!glBufferStorage && support_buffer_storage_es)
        glad_glBufferStorage = reinterpret_cast<PFNGLBUFFERSTORAGEPROC>(s_frame->get_proc_address("glBufferStorageEXT"));

    if (gl_state.surface_cache.support_unclamped_depth) {
        gl_state.clear_depth_unclamped = reinterpret_cast<decltype(gl_state.clear_depth_unclamped)>(s_frame->get_proc_address("glClearDepthdNV"));
        gl_state.surface_cache.support_unclamped_depth = gl_state.clear_depth_unclamped != nullptr;
    }

    LOG_INFO("OpenGL unnormalized depth: {}", gl_state.surface_cache.support_unclamped_depth ? "NV floating depth enabled" : "normalized fallback");
#ifndef __ANDROID__
    gl_state.support_vertex_attrib_binding = glBindVertexBuffer && glVertexAttribFormat && glVertexAttribIFormat && glVertexAttribBinding && glVertexBindingDivisor;
#endif

    // Only OpenGL ES lacks this function
    gl_state.counts_visible_pixels = glGetQueryObjectiv != nullptr;

#ifndef __ANDROID__
    // glReadPixels would clamp the negative values of signed surfaces to 0
    glClampColor(GL_CLAMP_READ_COLOR, GL_FALSE);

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
    GLint max_viewport_size[2] = {};
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, max_viewport_size);
    gl_state.viewport_limits.max_size = { static_cast<float>(max_viewport_size[0]), static_cast<float>(max_viewport_size[1]) };
#ifndef __ANDROID__
    // OpenGL ES has no such range, nor the larger viewport
    glGetFloatv(GL_VIEWPORT_BOUNDS_RANGE, gl_state.viewport_limits.bounds.data());
#endif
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
    display_mem = &mem;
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

    render_target->width = state.scale_size(params.width);
    render_target->height = state.scale_size(params.height);

    render_target->attachments.init(glGenTextures, glDeleteTextures);

    // a scene can be open, it still needs what is bound
    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);

    glBindTexture(GL_TEXTURE_2D, render_target->attachments[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, render_target->width, render_target->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // Without downscale the color has a pixel for each sample. The framebuffer is as large as its smallest attachment.
    const int sample_scale = params.multisampleMode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1;
    const GLsizei samples_width = state.scale_size(params.width * sample_scale);
    const GLsizei samples_height = state.scale_size(params.height * sample_scale);
    glBindTexture(GL_TEXTURE_2D, render_target->attachments[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH32F_STENCIL8, samples_width, samples_height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);

    if (state.features.use_mask_bit) {
        render_target->masktexture.init(glGenTextures, glDeleteTextures);
        glBindTexture(GL_TEXTURE_2D, render_target->masktexture[0]);
        // we need to make the masktexture format immutable, otherwise image load operations
        // won't work on mesa drivers
        render_target->mask_width = static_cast<uint16_t>(samples_width);
        render_target->mask_height = static_cast<uint16_t>(samples_height);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, render_target->mask_width, render_target->mask_height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLint previous_framebuffer = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, render_target->maskbuffer[0]);
        glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, render_target->masktexture[0], 0);
        GLenum drawbuffers[1] = { GL_COLOR_ATTACHMENT0 };
        glDrawBuffers(1, drawbuffers);
        glBindFramebuffer(GL_FRAMEBUFFER, previous_framebuffer);
    }

    glBindTexture(GL_TEXTURE_2D, previous_texture);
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

void set_context(GLState &state, GLContext &context, MemState &mem, const GLRenderTarget *rt, const FeatureState &features) {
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

    context.current_framebuffer = state.surface_cache.retrieve_framebuffer_handle(
        state, mem, color_surface_fin, ds_surface_fin, &current_color_attachment_handle, &current_ds_attachment_handle);
    context.current_color_attachment = current_color_attachment_handle;
    context.current_ds_attachment = current_ds_attachment_handle;
    const bool macroblock_sync = context.render_target && context.render_target->has_macroblock_sync;
    state.surface_cache.begin_scene(mem, context.record.color_surface.data, macroblock_sync);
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
    // Sync depth/stencil based on depth stencil surface.
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    // A scene without draws leaves them as they are
    context.clear_depth_stencil_pending = !context.record.depth_stencil_surface.force_load;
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

// How the pixels of a color surface are read back
struct ReadbackFormat {
    GLenum format;
    GLenum type;
    HostPixels pixels;
};

static std::optional<ReadbackFormat> get_readback_format(SceGxmColorFormat format) {
    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
    if (const SceGxmColorBaseFormat image_format = get_image_format(format); image_format != base_format) {
        std::optional<ReadbackFormat> readback = get_readback_format(static_cast<SceGxmColorFormat>(image_format));
        if (readback)
            readback->pixels = can_store_color_surface(format, HostPixels::Rgba8) ? HostPixels::Rgba8 : HostPixels::Rg16;
        return readback;
    }

    switch (base_format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
        return ReadbackFormat{ GL_RED, GL_UNSIGNED_BYTE, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
        return ReadbackFormat{ GL_RG, GL_UNSIGNED_BYTE, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
        return ReadbackFormat{ GL_RGBA, GL_UNSIGNED_BYTE, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8:
        return ReadbackFormat{ GL_RGBA, GL_BYTE, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
        return ReadbackFormat{ GL_RGBA, GL_UNSIGNED_BYTE, HostPixels::Rgba8 };
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return ReadbackFormat{ GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return ReadbackFormat{ GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F16:
        return ReadbackFormat{ GL_RED, GL_HALF_FLOAT, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16:
        return ReadbackFormat{ GL_RG, GL_HALF_FLOAT, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
        return ReadbackFormat{ GL_RGBA, GL_HALF_FLOAT, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F32:
        return ReadbackFormat{ GL_RED, GL_FLOAT, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_F32F32:
        return ReadbackFormat{ GL_RG, GL_FLOAT, HostPixels::Guest };
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10:
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9:
        return ReadbackFormat{ GL_RGBA, GL_HALF_FLOAT, HostPixels::Rgba16f };
    default:
        return std::nullopt;
    }
}

const uint8_t *GLReadbackBuffer::map(size_t size) {
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    const auto *pixels = static_cast<const uint8_t *>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(size), GL_MAP_READ_BIT));
    mapped = pixels != nullptr;
    if (mapped)
        return pixels;

    // the mapping can fail (out of memory), read the buffer back with a copy instead of leaving the guest surface stale
    LOG_ERROR_ONCE("Mapping a surface readback buffer failed, copying it instead");
    // OpenGL ES does not have it
    if (!glGetBufferSubData)
        return nullptr;
    // drop the error of the mapping so that only the copy is checked
    while (glGetError() != GL_NO_ERROR) {
    }
    copy.resize(size);
    glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(size), copy.data());
    return glGetError() == GL_NO_ERROR ? copy.data() : nullptr;
}

void GLReadbackBuffer::unmap() {
    if (mapped)
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    mapped = false;
    copy = {};
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

GLReadbackBuffer::~GLReadbackBuffer() {
    glDeleteBuffers(1, &pbo);
}

std::unique_ptr<ReadbackBuffer> GLState::bind_readback_buffer(size_t size) {
    if (std::unique_ptr<ReadbackBuffer> buffer = readback_buffers.take(size)) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<const GLReadbackBuffer &>(*buffer).pbo);
        return buffer;
    }
    auto buffer = std::make_unique<GLReadbackBuffer>();
    glGenBuffers(1, &buffer->pbo);
    buffer->capacity = size;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer->pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(size), nullptr, GL_STREAM_READ);
    return buffer;
}

std::optional<SurfaceStore> GLState::start_color_store(MemState &mem, GLuint texture, const SurfaceDesc &surface) {
    R_PROFILE(__func__);

    if (!can_store_surfaces)
        return std::nullopt;

    const SceGxmColorBaseFormat base_format = surface.base_format();
    const std::optional<ReadbackFormat> readback_format = get_readback_format(surface.format);
    if (!readback_format) {
        LOG_ERROR_ONCE("Color format not implemented: {}, report this to developer", fmt::underlying(surface.format));
        return std::nullopt;
    }

    const GLsizei width = static_cast<GLsizei>(surface.width);
    const GLsizei height = static_cast<GLsizei>(surface.height);
    // glReadPixels can't read integer storage as floats
    const bool read_raw = features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format);
    const GLenum format = read_raw ? color::get_raw_store_upload_format_type(base_format) : readback_format->format;
    const GLenum type = read_raw ? color::get_raw_store_upload_data_type(base_format) : readback_format->type;

    // the draws may have stored the color through an image
    if (features.should_use_shader_interlock())
        glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT);

    // read what is stored, without converting from sRGB in the downscale blit
    const GLboolean srgb_enabled = surface_cache.support_srgb_decode && glIsEnabled(GL_FRAMEBUFFER_SRGB);
    if (srgb_enabled)
        glDisable(GL_FRAMEBUFFER_SRGB);

    GLint previous_read_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    // the framebuffer of the scene may draw to another view of the texture, read the texture itself
    if (!readback_framebuffer)
        glGenFramebuffers(1, &readback_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readback_framebuffer);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);

    if (res_multiplier != 1.0f) {
        // scale on the GPU so that only the guest-sized image is read back
        const GLenum internal_format = read_raw ? color::get_raw_store_internal_type(base_format) : color::translate_internal_format(get_image_format(surface.format));
        const GLuint scaled = get_downscale_target(surface.width, surface.height, internal_format).framebuffer;
        GLint previous_draw_framebuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scaled);
        glBlitFramebuffer(0, 0, scale_size(surface.width), scale_size(surface.height),
            0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, scaled);
    }

    auto &surface_writes = surface_state(mem)->surface_writes;
    surface_writes.mark_stored(surface);
    SurfaceStore store{ .surface = surface, .pixels = readback_format->pixels, .tracking = surface_writes.get_tracking(surface.address) };
    // the rows are packed with the default alignment of 4 bytes
    store.row_bytes = align(surface.width * host_bytes_per_pixel(base_format, store.pixels), 4);
    const size_t size = static_cast<size_t>(store.row_bytes) * surface.height;

    store.buffer = bind_readback_buffer(size);
    glReadPixels(0, 0, width, height, format, type, nullptr);
    if (srgb_enabled)
        glEnable(GL_FRAMEBUFFER_SRGB);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_framebuffer);
    return store;
}

std::optional<SurfaceStore> GLState::start_samples_store(MemState &mem, const SurfaceDesc &surface) {
    R_PROFILE(__func__);

    const GLDepthStencilSurfaceCacheInfo *info = surface_cache.find_samples(mem, surface);
    if (!info)
        return std::nullopt;

    const GLsizei width = static_cast<GLsizei>(surface.width);
    const GLsizei height = static_cast<GLsizei>(surface.height);

    GLint previous_read_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    if (!samples_readback_framebuffer)
        glGenFramebuffers(1, &samples_readback_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, samples_readback_framebuffer);
    glReadBuffer(GL_NONE);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, info->gl_texture[0], 0);

    if (res_multiplier != 1.0f) {
        const GLuint scaled = get_downscale_target(surface.width, surface.height, info->internal_format).framebuffer;
        GLint previous_draw_framebuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scaled);
        glBlitFramebuffer(0, 0, scale_size(width), scale_size(height),
            0, 0, width, height, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, scaled);
    }

    SurfaceStore store{ .surface = surface, .mem = &mem, .tracking = surface_state(mem)->surface_writes.get_samples_tracking(surface) };
    store.buffer = bind_readback_buffer(host_samples_size(surface));
    // The rows are packed with the default alignment of 4 bytes
    glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(surface.width));
    if (surface.has_depth())
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    if (surface.has_stencil())
        glReadPixels(0, 0, width, height, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, reinterpret_cast<void *>(static_cast<uintptr_t>(host_stencil_offset(surface))));
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_framebuffer);
    return store;
}

void GLState::load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) {
    R_PROFILE(__func__);

    // Both have the same size and are in the same texture
    const SurfaceDesc &first = loaded[0] ? *loaded[0] : *loaded[1];
    const std::optional<SurfaceDesc> depth = describe_depth(surface, first.width, first.height);
    const GLDepthStencilSurfaceCacheInfo *info = surface_cache.find_samples(mem, depth ? *depth : *describe_stencil(surface, first.width, first.height));
    if (!info)
        return;

    std::array<std::optional<std::vector<uint8_t>>, 2> guest_samples;
    for (size_t sample_index = 0; sample_index < loaded.size(); ++sample_index) {
        if (!loaded[sample_index])
            continue;
        guest_samples[sample_index] = read_surface_memory(mem, *loaded[sample_index]);
        if (!guest_samples[sample_index])
            return;
    }

    // OpenGL only takes a depth as a float together with a stencil, in a word each
    const uint32_t count = first.width * first.height;
    loaded_depth_stencil.resize(static_cast<size_t>(count) * 2);
    for (uint32_t i = 0; i < count; i++) {
        loaded_depth_stencil[i * 2] = std::bit_cast<uint32_t>(surface.background_depth);
        loaded_depth_stencil[i * 2 + 1] = surface.stencil;
    }
    for (size_t sample_index = 0; sample_index < loaded.size(); ++sample_index) {
        const std::optional<SurfaceDesc> &samples = loaded[sample_index];
        if (!samples)
            continue;
        loaded_samples.resize(host_samples_size(*samples));
        load_depth_stencil(*samples, guest_samples[sample_index]->data(), loaded_samples.data());
        if (samples->has_depth()) {
            for (uint32_t i = 0; i < count; i++)
                memcpy(&loaded_depth_stencil[i * 2], loaded_samples.data() + i * sizeof(float), sizeof(float));
        }
        // Stencil in memory of its own is used instead of the one next to the depth
        if (samples->has_stencil() && !(samples->has_depth() && loaded[1])) {
            const uint8_t *stencil = loaded_samples.data() + host_stencil_offset(*samples);
            const uint32_t row_bytes = host_stencil_row_bytes(*samples);
            for (uint32_t y = 0; y < first.height; y++) {
                for (uint32_t x = 0; x < first.width; x++)
                    loaded_depth_stencil[(y * first.width + x) * 2 + 1] = stencil[y * row_bytes + x];
            }
        }
    }

    const GLsizei width = static_cast<GLsizei>(first.width);
    const GLsizei height = static_cast<GLsizei>(first.height);
    const bool scaled = res_multiplier != 1.0f;
    // Depth of other scenes that only the texture has stays in it when the scene has none, and OpenGL can only leave it out of a blit
    const bool keeps_depth = !depth && !surface_state(mem)->surface_writes.has_samples_in_memory(info->surface.depth_data.address(), SamplesKind::Depth);
    const bool blits = scaled || keeps_depth;
    const DownscaleTarget *guest_sized = blits ? &get_downscale_target(first.width, first.height, info->internal_format) : nullptr;

    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    glBindTexture(GL_TEXTURE_2D, blits ? guest_sized->texture : info->gl_texture[0]);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(first.width));
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, loaded_depth_stencil.data());
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindTexture(GL_TEXTURE_2D, previous_texture);
    if (!blits)
        return;

    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    GLint previous_read_framebuffer = 0;
    GLint previous_draw_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    if (!samples_readback_framebuffer)
        glGenFramebuffers(1, &samples_readback_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, guest_sized->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, samples_readback_framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, info->gl_texture[0], 0);
    glBlitFramebuffer(0, 0, width, height, 0, 0, scale_size(width), scale_size(height),
        (keeps_depth ? 0 : GL_DEPTH_BUFFER_BIT) | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
}

bool GLState::load_color_surface(MemState &mem, GLuint texture, const SurfaceDesc &surface) {
    R_PROFILE(__func__);

    const SceGxmColorBaseFormat base_format = surface.base_format();
    const std::optional<ReadbackFormat> readback_format = get_readback_format(surface.format);
    if (!can_store_surfaces || !readback_format)
        return false;

    const auto guest_pixels = read_surface_memory(mem, surface);
    if (!guest_pixels)
        return false;

    const GLsizei width = static_cast<GLsizei>(surface.width);
    const GLsizei height = static_cast<GLsizei>(surface.height);
    // the rows are packed with the default alignment of 4 bytes
    const uint32_t row_bytes = align(surface.width * host_bytes_per_pixel(base_format, readback_format->pixels), 4);
    const GLsizeiptr size = static_cast<GLsizeiptr>(row_bytes) * height;
    if (!upload_buffer)
        glGenBuffers(1, &upload_buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, upload_buffer);
    // the last upload may still use the old storage
    glBufferData(GL_PIXEL_UNPACK_BUFFER, size, nullptr, GL_STREAM_DRAW);
    auto *pixels = static_cast<uint8_t *>(glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, size, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
    if (!pixels) {
        LOG_ERROR_ONCE("Could not map a buffer to load a surface");
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        return false;
    }
    renderer::load_color_surface(surface, guest_pixels->data(), readback_format->pixels, pixels, row_bytes, { 0, 0, surface.width, surface.height });
    if (!glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER)) {
        LOG_ERROR_ONCE("The buffer to load a surface lost its pixels");
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        return false;
    }

    // integer storage can't be loaded from floats
    const bool load_raw = features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format);
    const GLenum format = load_raw ? color::get_raw_store_upload_format_type(base_format) : readback_format->format;
    const GLenum type = load_raw ? color::get_raw_store_upload_data_type(base_format) : readback_format->type;

    // the draws may have stored the color through an image
    if (features.should_use_shader_interlock())
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);

    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    if (res_multiplier == 1.0f) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format, type, nullptr);
    } else {
        const GLenum internal_format = load_raw ? color::get_raw_store_internal_type(base_format) : color::translate_internal_format(get_image_format(surface.format));
        const DownscaleTarget &guest_sized = get_downscale_target(surface.width, surface.height, internal_format);
        glBindTexture(GL_TEXTURE_2D, guest_sized.texture);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format, type, nullptr);

        // keep the stored bytes, without converting to sRGB in the blit
        const GLboolean srgb_enabled = surface_cache.support_srgb_decode && glIsEnabled(GL_FRAMEBUFFER_SRGB);
        if (srgb_enabled)
            glDisable(GL_FRAMEBUFFER_SRGB);
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        GLint previous_read_framebuffer = 0;
        GLint previous_draw_framebuffer = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);

        if (!readback_framebuffer)
            glGenFramebuffers(1, &readback_framebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, guest_sized.framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, readback_framebuffer);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        glBlitFramebuffer(0, 0, width, height, 0, 0, scale_size(width), scale_size(height),
            GL_COLOR_BUFFER_BIT, GL_NEAREST);

        glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
        if (srgb_enabled)
            glEnable(GL_FRAMEBUFFER_SRGB);
    }
    glBindTexture(GL_TEXTURE_2D, previous_texture);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return true;
}

void GLState::end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) {
    GLContext &context = static_cast<GLContext &>(scene_context);

    // the render target is no longer read as it was at the scene start
    surface_cache.end_scene(mem);

    std::optional<SurfaceStore> color_store;
    if (store)
        color_store = start_color_store(mem, context.current_color_attachment, surface);
    if (!color_store && context.visibility_queries.empty())
        return;

    completions.push(GpuWait{ reinterpret_cast<uintptr_t>(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) });

    if (color_store) {
        color_store->mem = &mem;
        color_store->watch_reads = watch_reads;
        completions.push(std::move(*color_store));
    }
}

void GLState::store_surface(MemState &mem, const SurfaceDesc &surface) {
    std::optional<SurfaceStore> store;
    if (surface.samples)
        store = start_samples_store(mem, surface);
    else if (const GLuint texture = surface_cache.find_color_surface(mem, surface))
        store = start_color_store(mem, texture, surface);
    if (!store)
        return;
    store->mem = &mem;
    store->watch_reads = disable_surface_sync;
    completions.push(GpuWait{ reinterpret_cast<uintptr_t>(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) });
    completions.push(std::move(*store));
}

uint32_t GLState::take_query_result(uint32_t query) {
    GLuint result = 0;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &result);
    free_visibility_queries.push_back(query);
    return result;
}

bool GLState::wait_fence(uint64_t fence, bool wait) {
    const GLsync sync = reinterpret_cast<GLsync>(static_cast<uintptr_t>(fence));
    if (glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, wait ? 1'000'000'000 : 0) == GL_TIMEOUT_EXPIRED)
        return false;
    glDeleteSync(sync);
    return true;
}

const DownscaleTarget &GLState::get_downscale_target(uint32_t width, uint32_t height, GLenum internal_format) {
    for (const DownscaleTarget &target : downscale_targets) {
        if (target.width == width && target.height == height && target.internal_format == internal_format)
            return target;
    }

    DownscaleTarget target{ width, height, internal_format };
    // the draws of the scene may still use the bound texture
    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    glGenTextures(1, &target.texture);
    glBindTexture(GL_TEXTURE_2D, target.texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glBindTexture(GL_TEXTURE_2D, previous_texture);

    GLint previous_draw_framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGenFramebuffers(1, &target.framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target.framebuffer);
    const bool is_depth = internal_format == GL_DEPTH32F_STENCIL8 || internal_format == UNCLAMPED_DEPTH_STENCIL_FORMAT;
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, is_depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_framebuffer);

    return downscale_targets.emplace_back(target);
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
                mem, display_frame.base, display_frame.image_size.x, display_frame.image_size.y, display_frame.pitch, uvs, this->res_multiplier, texture_size, surface_format);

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
    if (!display_mem)
        return {};
    return surface_cache.dump_frame(*display_mem, frame.base, width, height, frame.pitch, res_multiplier);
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

    completions.stop(*this);
    readback_buffers.clear();
    clear_surface_states();
    if (!free_visibility_queries.empty())
        glDeleteQueries(static_cast<GLsizei>(free_visibility_queries.size()), free_visibility_queries.data());
    free_visibility_queries.clear();
    for (const DownscaleTarget &target : downscale_targets) {
        glDeleteFramebuffers(1, &target.framebuffer);
        glDeleteTextures(1, &target.texture);
    }
    downscale_targets.clear();
    if (readback_framebuffer) {
        glDeleteFramebuffers(1, &readback_framebuffer);
        readback_framebuffer = 0;
    }
    if (samples_readback_framebuffer) {
        glDeleteFramebuffers(1, &samples_readback_framebuffer);
        samples_readback_framebuffer = 0;
    }
    if (upload_buffer) {
        glDeleteBuffers(1, &upload_buffer);
        upload_buffer = 0;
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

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

#pragma once

#include <glutil/object.h>
#include <glutil/object_array.h>
#include <renderer/types.h>
#include <shader/spirv_recompiler.h>
#include <util/hash.h>

#include <renderer/gl/ring_buffer.h>
#include <renderer/texture_cache.h>
#include <shader/uniform_block.h>

#include <glad/glad.h>

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

// Our glad build does not expose GL_ARB_parallel_shader_compile / GL_KHR_parallel_shader_compile,
// so the token is defined manually here. Both extensions use the same value.
#ifndef GL_COMPLETION_STATUS_ARB
#define GL_COMPLETION_STATUS_ARB 0x91B1
#endif

struct SceGxmProgramParameter;

namespace renderer::gl {
struct ExcludedUniform {
    std::string name;
    GLuint program;
};

inline bool operator==(const ExcludedUniform &lhs, const ExcludedUniform &rhs) {
    return (lhs.name == rhs.name) && (lhs.program == rhs.program);
}

using ShaderCache = std::map<Sha256Hash, SharedGLObject>;
using ProgramHashes = std::tuple<Sha256Hash, Sha256Hash>;

enum class ProgramStatus {
    // glLinkProgram has been issued but completion has not been observed yet.
    // Only reachable when asynchronous compilation is enabled.
    Compiling,
    // The program is linked and can be used for drawing.
    Ready,
    // Linking failed. The entry is kept so that we do not endlessly retry it.
    Failed
};

struct CachedProgram {
    SharedGLObject program;
    ProgramStatus status = ProgramStatus::Compiling;
};

using ProgramCache = std::map<ProgramHashes, CachedProgram>;

// A program whose linking has been issued but not yet completed.
// The shaders are kept alive here because glDetachShader is deferred until completion.
struct PendingProgram {
    ProgramHashes hashes;
    SharedGLObject program;
    SharedGLObject frag_shader;
    SharedGLObject vert_shader;
    // the geometry shader giving the fragment shader the corners of the triangles, if any
    SharedGLObject geom_shader;
};

struct ShaderTranslation;

// A program linked by the compile worker, linked again on the render thread once it is done
struct WorkerProgram {
    ProgramHashes hashes;
    std::shared_ptr<const ShaderTranslation> frag;
    std::shared_ptr<const ShaderTranslation> vert;
    bool spirv;
};

enum class ShaderStatus {
    // A worker thread is turning the gxp program into GLSL or SPIR-V.
    Translating,
    // The generated source is available and the GL shader object can be created.
    Ready,
    // Translation failed.
    Failed
};

// The result of translating one gxp program, shared between a worker thread and the
// render thread. Only the worker writes to it, and only before publishing the status.
struct ShaderTranslation {
    std::atomic<ShaderStatus> status{ ShaderStatus::Translating };

    std::string glsl;
    std::vector<uint32_t> spirv;
};

// Everything a worker thread needs to translate a shader without touching anything
// that the render thread may concurrently modify.
struct ShaderTranslateRequest {
    // Shared ownership: the entry may be dropped from the map while a worker still holds it,
    // for instance when asynchronous compilation is turned off from the UI thread.
    std::shared_ptr<ShaderTranslation> target;

    // The gxp program is guest memory. It is kept alive for the duration of the request
    // by the refcount below, which SceGxm waits on before destroying a program.
    const SceGxmProgram *program;
    std::atomic<uint32_t> *refcount;

    bool is_vertex;
    bool maskupdate;
    bool spirv;
    bool use_shader_cache;

    // The render thread changes these while a worker translates, so the worker gets its own
    FeatureState features;
    std::string shader_version;

    shader::Hints hints;
    // hints.attributes points here: the vertex program's own vector must not be
    // read from a worker thread.
    std::vector<SceGxmVertexAttribute> attributes;
};

typedef std::vector<ExcludedUniform> ExcludedUniforms; // vector instead of unordered_set since it's much faster for few elements
using UniformTypes = std::map<GLuint, GLenum>;

class GLTextureCache : public TextureCache {
public:
    GLObjectArray<TextureCacheSize> textures;
    // staging buffer letting large uploads return before the GPU has consumed the data
    GLObjectArray<1> upload_pbo;
    std::array<GLenum, TextureCacheSize> targets{};
    // the compressed uploads must use the internal format of the texture
    std::array<GLenum, TextureCacheSize> internal_formats{};
    size_t current_index = 0;
    bool support_srgb_r8 = false;
    bool support_srgb_rg8 = false;

    GLenum linear_to_srgb(GLenum format) const;

    bool init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id);
    void cleanup();
    void select(size_t index, const SceGxmTexture &texture) override;
    void configure_texture(const SceGxmTexture &texture) override;
    void upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) override;

    void import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) override;

private:
    void upload_uncompressed_through_pbo(GLenum upload_type, uint32_t mip_index, uint32_t width, uint32_t height, GLenum format, GLenum type, const void *pixels, size_t size);
};

struct GLRenderTarget;
struct GLVertexProgram;

struct GLVertexAttribDesc {
    GLuint location;
    GLint component_count;
    GLenum type;
    GLboolean normalized;
    bool upload_integral;
    uint16_t stream_index;
    uint16_t stride;
    uint32_t offset;
    GLuint divisor;
};

struct GLStateCache {
    bool blend_state_valid = false;
    bool color_mask_valid = false;
    bool cull_valid = false;
    bool depth_func_valid = false;
    bool depth_mask_valid = false;
    bool scissor_valid = false;
    bool scissor_rect_valid = false;
    bool viewport_valid = false;
    bool depth_range_valid = false;
    bool polygon_mode_valid = false;
    bool point_line_width_valid = false;
    bool depth_bias_valid = false;

    bool blend_enabled = false;
    GLboolean color_mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLenum blend_color_func = GL_FUNC_ADD;
    GLenum blend_alpha_func = GL_FUNC_ADD;
    GLenum blend_color_src = GL_ONE;
    GLenum blend_color_dst = GL_ZERO;
    GLenum blend_alpha_src = GL_ONE;
    GLenum blend_alpha_dst = GL_ZERO;

    SceGxmCullMode cull_mode = SCE_GXM_CULL_NONE;
    GLenum depth_func = GL_LESS;
    GLboolean depth_mask = GL_TRUE;

    bool scissor_enabled = false;
    GLint scissor[4] = { 0, 0, 0, 0 };
    // The region clip, which the scissor set is, or what the guard band leaves of it (see sync_scissor)
    bool region_enabled = false;
    GLint region[4] = { 0, 0, 0, 0 };
    GLint viewport[4] = { 0, 0, 0, 0 };
    GLfloat viewport_float[4] = { 0, 0, 0, 0 };
    bool viewport_is_float = false;
    // How many times larger than viewport_float, around its center, the viewport set is (see get_clipped_guard_band)
    GLfloat viewport_growth = 1.0f;

    GLenum polygon_mode = GL_FILL;
    GLfloat line_width = 1.0f;
    int depth_bias_factor = 0;
    int depth_bias_unit = 0;

    struct StencilFace {
        bool valid = false;
        GLenum sfail = GL_KEEP;
        GLenum dpfail = GL_KEEP;
        GLenum dppass = GL_KEEP;
        GLenum func = GL_ALWAYS;
        GLint ref = 0;
        GLuint compare_mask = 0xFF;
        GLuint write_mask = 0xFF;
    } stencil_front, stencil_back;

    void invalidate() {
        blend_state_valid = false;
        color_mask_valid = false;
        cull_valid = false;
        depth_func_valid = false;
        depth_mask_valid = false;
        scissor_valid = false;
        scissor_rect_valid = false;
        viewport_valid = false;
        depth_range_valid = false;
        polygon_mode_valid = false;
        point_line_width_valid = false;
        depth_bias_valid = false;
        stencil_front.valid = false;
        stencil_back.valid = false;
    }
};

struct GLContext : public renderer::Context {
    GLObjectArray<1> vertex_array;

    RingBuffer vertex_stream_ring_buffer;
    RingBuffer index_stream_ring_buffer;
    RingBuffer vertex_uniform_stream_ring_buffer;
    RingBuffer fragment_uniform_stream_ring_buffer;
    RingBuffer vertex_info_uniform_buffer;
    RingBuffer fragment_info_uniform_buffer;

    const GLRenderTarget *render_target{};

    GLObjectArray<SCE_GXM_MAX_VERTEX_STREAMS> stream_vertex_buffers;
    GLuint last_draw_program{ 0 };
    bool last_depth_replacement = false;
    uint32_t last_shader_blend = 0;
    // whether the blending was last synced for a draw the host blends in place of the shader of its program
    bool host_blends_draw = false;
    // the base format of the color surface the blending shader was made for
    SceGxmColorBaseFormat last_blend_color_format = SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8;
    bool last_vita_iterators = false;
    bool last_vita_lines = false;
    bool last_vita_depth = false;
    GLuint current_framebuffer{ 0 };
    GLuint current_color_attachment{ 0 };
    GLuint current_ds_attachment{ 0 };

    struct VisibilityQuery {
        Ptr<uint32_t> slot;
        bool increment;
        GLuint query;
    };
    Ptr<uint32_t> visibility_buffer;
    uint32_t visibility_size = 0;
    int32_t visibility_index = -1;
    bool visibility_enable = false;
    uint32_t visibility_requested_index = 0;
    bool visibility_increment = false;
    std::vector<VisibilityQuery> visibility_queries;
    // Before the first draw of the scene
    bool clear_depth_stencil_pending = false;

    uint64_t bound_vertex_program_id = 0;
    uint32_t enabled_attrib_mask = 0;
    uint32_t attrib_divisor_mask = 0;

    // what is below records state of the host context, which every guest context shares
    GLuint bound_program = 0;
    GLuint bound_color_image_tex = ~0u;
    GLenum bound_color_image_format = 0;
    GLuint bound_raw_image_tex = ~0u;
    GLuint bound_mask_image_tex = ~0u;
    GLuint bound_mask_sampler_tex = ~0u;
    std::array<GLuint, SCE_GXM_MAX_TEXTURE_UNITS * 2> bound_samplers{};
    GLStateCache state_cache;
    float cached_res_multiplier = -1.0f;
    float cached_surface_lod = 0.0f;

    void invalidate_host_bindings() {
        bound_program = 0;
        bound_color_image_tex = ~0u;
        bound_raw_image_tex = ~0u;
        bound_mask_image_tex = ~0u;
        bound_mask_sampler_tex = ~0u;
        bound_samplers.fill(~0u);
        state_cache.invalidate();
        // the program of the last draw may have been deleted by a recompilation meanwhile
        last_draw_vertex_program_hash = {};
        last_draw_fragment_program_hash = {};
    }

    std::pair<std::uint8_t *, std::size_t> vertex_uniform_buffer_storage_ptr{ nullptr, 0 };
    std::pair<std::uint8_t *, std::size_t> fragment_uniform_buffer_storage_ptr{ nullptr, 0 };

    shader::RenderVertUniformBlock previous_vert_info;
    shader::RenderFragUniformBlock previous_frag_info;

    shader::RenderVertUniformBlock current_vert_render_info{};
    shader::RenderFragUniformBlock current_frag_render_info{};

    std::vector<size_t> self_sampling_indices;
    // fragment texture units that filter the self-sampled color attachment through its mips
    std::uint32_t self_sampling_mipmap_units = 0;
    // by gamma mode and U/V wrap modes of the texture
    std::map<std::tuple<bool, GLenum, GLenum>, GLuint> point_surface_samplers;

    explicit GLContext();
    ~GLContext() override;
};

struct GLShaderStatics {
    ExcludedUniforms excluded_uniforms;
    UniformTypes uniform_types;
};

struct GLFragmentProgram : public renderer::FragmentProgram {
    GLShaderStatics statics;
    GLboolean color_mask_red = GL_TRUE;
    GLboolean color_mask_green = GL_TRUE;
    GLboolean color_mask_blue = GL_TRUE;
    GLboolean color_mask_alpha = GL_TRUE;
    bool blend_enabled = false;
    // whether the host blends when the shader, which blends otherwise, leaves a draw to it (see renderer::get_draw_shader_blend)
    bool host_blend_enabled = false;
    GLenum color_func = GL_FUNC_ADD;
    GLenum alpha_func = GL_FUNC_ADD;
    GLenum color_src = GL_ONE;
    GLenum color_dst = GL_ZERO;
    GLenum alpha_src = GL_ONE;
    GLenum alpha_dst = GL_ZERO;
};

struct GLVertexProgram : public renderer::VertexProgram {
    GLShaderStatics statics;
    uint64_t id = 0;
    std::vector<GLVertexAttribDesc> cached_attribs;
    std::array<GLsizei, SCE_GXM_MAX_VERTEX_STREAMS> stream_strides{};
    std::array<GLuint, SCE_GXM_MAX_VERTEX_STREAMS> stream_divisors{};
    uint16_t used_streams_mask = 0;
    bool attribs_cached = false;
    bool can_use_attrib_binding = false;
};

struct GLRenderTarget : public renderer::RenderTarget {
    uint16_t width;
    uint16_t height;
    // a 4x MSAA target can be drawn without downscale to surfaces twice as big
    uint16_t mask_width;
    uint16_t mask_height;
    GLObjectArray<1> maskbuffer;
    GLObjectArray<1> masktexture;
    GLObjectArray<2> attachments;

    // the mask is only written by mask update draws, so clearing it again to the same value is useless
    mutable int mask_clear_value = -1;

    ~GLRenderTarget() override = default;
};
} // namespace renderer::gl

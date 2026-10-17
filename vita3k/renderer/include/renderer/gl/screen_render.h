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
#include <util/fs.h>
#include <util/types.h>

namespace renderer::gl {

enum class ScreenFilter {
    BILINEAR,
    NEAREST,
    BICUBIC,
    FXAA,
    SMAA,
    FSR,
};

class ScreenRenderer {
public:
    ScreenRenderer() = default;
    ~ScreenRenderer();

    bool init(const fs::path &static_assets, bool support_srgb_decode);
    void render(const SceFVector2 &viewport_pos, const SceFVector2 &viewport_size, const float *uvs, const GLuint texture, const SceFVector2 texture_size, GLuint default_fbo = 0, GLuint front_texture = 0, const float *front_uvs = nullptr, float front_alpha = 1.0f);

    void destroy();

    // Fallback in case surface cache does not contain what we want
    // For homebrew that does not use GXM
    GLuint get_resident_texture() const {
        return m_screen_texture;
    }
    GLuint get_background_texture() const {
        return m_background_texture;
    }

    void set_filter(ScreenFilter new_filter);

private:
    struct screen_vertex {
        GLfloat pos[3];
        GLfloat uv[2];
    };

    static constexpr size_t screen_vertex_size = sizeof(screen_vertex);
    static constexpr uint32_t screen_vertex_count = 4;

    using screen_vertices_t = screen_vertex[screen_vertex_count];

    // compiles the three SMAA programs and uploads the precomputed lookup tables,
    // returns false (and leaves SMAA unusable) if anything went wrong
    bool init_smaa(const fs::path &static_assets);
    // (re)creates the offscreen edges/blend targets when the source resolution changes
    void resize_smaa_targets(GLsizei width, GLsizei height);
    // runs the edge detection and blending weight passes into the offscreen targets
    void render_smaa_offscreen(GLuint texture, const SceFVector2 &texture_size);
    // compiles the two FSR programs (upscaling then sharpening), returns false
    // (and leaves FSR unusable) if anything went wrong
    bool init_fsr(const fs::path &static_assets);
    // (re)creates the intermediate upscaled target when the output size changes
    void resize_fsr_target(GLsizei width, GLsizei height);
    // upscales the source into the intermediate target, then sharpens it onto the screen
    void render_fsr(const SceFVector2 &viewport_pos, const SceFVector2 &viewport_size, const float *uvs, const SceFVector2 &texture_size, GLuint default_fbo);
    void setup_vertex_attributes(GLuint program);
    void set_uvs(const float *uvs);

    ScreenFilter m_filter = ScreenFilter::BILINEAR;

    GLuint m_vao{ 0 };
    GLuint m_vbo{ 0 };
    GLuint m_last_vao_program{ 0 };
    GLint m_fxaa_inv_frame_size_loc{ -1 };
    GLint m_smaa_edge_rt_metrics_loc{ -1 };
    GLint m_smaa_blend_rt_metrics_loc{ -1 };
    GLint m_smaa_neighborhood_rt_metrics_loc{ -1 };
    GLint m_fsr_easu_input_region_loc{ -1 };
    GLint m_fsr_easu_texture_size_loc{ -1 };
    GLint m_fsr_easu_output_size_loc{ -1 };
    GLint m_fsr_rcas_output_origin_loc{ -1 };
    GLint m_fsr_rcas_sharpness_loc{ -1 };
    SharedGLObject m_render_shader_nofilter;
    SharedGLObject m_render_shader_layer;
    SharedGLObject m_render_shader_fxaa;
    SharedGLObject m_render_shader_bicubic;
    GLuint m_screen_texture{ 0 };
    GLuint m_background_texture{ 0 };
    GLuint m_sampler_linear{ 0 };
    GLuint m_sampler_nearest{ 0 };
    bool m_support_srgb_decode = false;

    // Intermediate target for running FXAA at the rendering resolution
    GLuint m_fxaa_fbo{ 0 };
    GLuint m_fxaa_texture{ 0 };
    int m_fxaa_width{ 0 };
    int m_fxaa_height{ 0 };

    const SharedGLObject &current_shader() const;
    GLuint current_sampler() const;

    float last_uvs[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

    // SMAA: two offscreen passes at the source resolution followed by a screen pass
    SharedGLObject m_smaa_shader_edge;
    SharedGLObject m_smaa_shader_blend;
    SharedGLObject m_smaa_shader_neighborhood;
    // full source quad (uv 0..1), used by the two offscreen passes
    GLuint m_smaa_vao{ 0 };
    GLuint m_smaa_vbo{ 0 };
    GLuint m_smaa_area_texture{ 0 };
    GLuint m_smaa_search_texture{ 0 };
    GLuint m_smaa_edges_texture{ 0 };
    GLuint m_smaa_blend_texture{ 0 };
    GLuint m_smaa_edges_fbo{ 0 };
    GLuint m_smaa_blend_fbo{ 0 };
    GLsizei m_smaa_width{ 0 };
    GLsizei m_smaa_height{ 0 };

    // FSR: EASU upscales into an intermediate target of the output size, RCAS sharpens it onto the screen
    SharedGLObject m_fsr_shader_easu;
    SharedGLObject m_fsr_shader_rcas;
    GLuint m_fsr_texture{ 0 };
    GLuint m_fsr_fbo{ 0 };
    GLsizei m_fsr_width{ 0 };
    GLsizei m_fsr_height{ 0 };
};

} // namespace renderer::gl

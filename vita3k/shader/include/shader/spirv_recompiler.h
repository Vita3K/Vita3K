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

#include <gxm/types.h>
#include <shader/usse_translator_types.h>
#include <shader/usse_types.h>

#include <features/state.h>

#include <array>
#include <string>
#include <vector>

namespace shader {

static constexpr int COLOR_ATTACHMENT_TEXTURE_SLOT_IMAGE = 0;
static constexpr int MASK_TEXTURE_SLOT_IMAGE = 1;
static constexpr int COLOR_ATTACHMENT_RAW_TEXTURE_SLOT_IMAGE = 3;
// texture unit of the mask in OpenGL SPIR-V shaders, after the fragment and vertex textures
static constexpr int MASK_TEXTURE_SLOT_SAMPLER = 32;
static constexpr uint32_t CURRENT_VERSION = 32;
// fragment shader using the rendering surface as a storage image (because of shader interlock) have a line
// layout (constant_id = GAMMA_CORRECTION_SPECIALIZATIO_ID) const bool is_srgb = false;
// Setting this constant to true performs gamma correction in the shader
static constexpr uint32_t GAMMA_CORRECTION_SPECIALIZATION_ID = 0;

// With high accuracy, a fragment shader drawing triangles interpolates its inputs as a Vita does, from the
// corners of the triangle, which a geometry shader gives it: the vertex shader writes the position of the
// vertex on the surface and its w at VITA_POSITION_LOCATION, and the geometry shader passes each input on
// and gives the fragment shader, flat, the value of the k-th input at corner i at
// VITA_CORNERS_BASE_LOCATION + 3 * k + i, then the positions at VITA_CORNERS_BASE_LOCATION + 3 * count + i.
static constexpr uint32_t VITA_POSITION_LOCATION = 14;
static constexpr uint32_t VITA_CORNERS_BASE_LOCATION = 16;
// The most inputs interpolated so, for the locations a fragment shader can take: with 3 inputs it takes the locations up to 27,
// which with gl_FragCoord and gl_FrontFacing are 117 of the 128 input components every GPU has, and a 4th input would take 129
static constexpr uint32_t MAX_VITA_ITERATORS = 3;
// With high accuracy, lines are drawn as a Vita draws them: a geometry shader turns each into a quad that covers
// its pixels, and gives the fragment shader, flat, at VITA_LINE_LOCATION, the ends of the line it picks its pixels
// from, in 16ths of a pixel of the surface: (x, y) of the start, then (x, y) of the end. An x of INT_MIN tells the
// fragment shader to draw the whole quad, for a line it cannot test (see create_vita_line_geometry_shader).
// A Vita interpolates the inputs along a line as over a triangle: the geometry shader gives the fragment shader the
// corners of one, as for triangles, from VITA_LINE_CORNERS_BASE_LOCATION.
static constexpr uint32_t VITA_LINE_LOCATION = VITA_CORNERS_BASE_LOCATION;
static constexpr uint32_t VITA_LINE_CORNERS_BASE_LOCATION = VITA_LINE_LOCATION + 1;
// With FeatureState::emulate_vita_depth, the vertex shader writes the depth of the vertex on the surface at
// VITA_VERTEX_DEPTH_LOCATION, which the corners leave free between it and the geometry shader. The geometry shader
// gives the fragment shader of a triangle, flat, the three vectors of shader::create_vita_depth_setup at
// VITA_DEPTH_LOCATIONS, those the inputs and the corners leave it: the location 29 is the last one that fits in the
// 128 input components with gl_FragCoord and gl_FrontFacing
static constexpr uint32_t VITA_VERTEX_DEPTH_LOCATION = 16;
static constexpr std::array<uint32_t, 3> VITA_DEPTH_LOCATIONS = { 14, 28, 29 };
// With high accuracy, the geometry shader clips a triangle to the guard band of a Vita as a Vita does (see
// create_vita_iterator_geometry_shader), from what the vertex shader writes for it alone, which the fragment shader
// does not take. At VITA_CLIP_LOCATION: the x and y of the vertex in clip space as the vertex program left them, how
// many units of the viewport a pixel of the surface takes, and 0 when the triangle is not to be clipped, else what the
// y of the host is multiplied by. At VITA_VIEWPORT_LOCATION: the scale of the viewport in x and y, then its offset.
static constexpr uint32_t VITA_CLIP_LOCATION = 17;
static constexpr uint32_t VITA_VIEWPORT_LOCATION = 18;
// The components a vertex shader must be able to write, and a geometry shader to take, for all of the above. The vertex
// shader only writes them with FeatureState::support_vita_iterators, as a GPU may not have as many
static constexpr uint32_t VITA_VERTEX_OUTPUT_COMPONENTS = 4 * (VITA_VIEWPORT_LOCATION + 1);
static_assert(VITA_VIEWPORT_LOCATION > VITA_VERTEX_DEPTH_LOCATION);

enum struct Target {
    GLSLOpenGL,
    SpirVOpenGL,
    SpirVVulkan
};

// Hints given while compiling the shader
// For example, the gxp shader knows at runtime the swizzle of the color surface
// or the format / number of components of the sampled images, but we can't
struct Hints {
    // used when symbols are stripped
    // also used when scaled attribute formats are not supported and conversion must be done in the shader
    const std::vector<SceGxmVertexAttribute> *attributes;
    // color format of the surface, used for the opengl renderer when the GPU does not support features.support_unknown_format
    // I'm asking for the format instead of the base format as the swizzle might be used in future updates for surfaces with only 1 or 2 components
    SceGxmColorFormat color_format;
    bool masked_framebuffer_fetch = false;
    bool gl_depth_replacement = false;
    // the fragments are tested against the mask image, which is not needed while no fragment is rejected by it
    bool mask_test = false;
    // When not 0, the SceGxmBlendInfo the shader blends with, reading the surface, for a blend the host cannot do
    uint32_t shader_blend = 0;
    // The fragment shader interpolates its inputs from the corners of the triangle a geometry shader gives it
    bool vita_iterators = false;
    // The fragment shader draws the pixels of the line a geometry shader gives it, as a Vita does (see VITA_LINE_LOCATION)
    bool vita_lines = false;
    // The fragment shader writes the depth a Vita computes for the pixels of a triangle, from what a geometry shader
    // gives it (see VITA_DEPTH_LOCATIONS)
    bool vita_depth = false;

    // we need to have the texture formats of the sampled textures in three cases:
    // - when doing dependent texture queries with unknown format we need to know the format
    // - when sampling, we need to know the component count of a texture
    // - when sampling into halves, a Vita converts U16 and S16 textures in another way (has_low_byte_halves)
    SceGxmTextureFormat vertex_textures[SCE_GXM_MAX_TEXTURE_UNITS];
    SceGxmTextureFormat fragment_textures[SCE_GXM_MAX_TEXTURE_UNITS];
};

// Whether the shader reads the color of the surface: the program does, or the shader blends
inline bool reads_frag_color(const SceGxmProgram &program, const Hints &hints) {
    return program.is_frag_color_used() || (program.is_fragment() && hints.shader_blend != 0);
}

struct GeneratedShader {
    std::string glsl;
    usse::SpirvCode spirv;
};

// Dump generated SPIR-V disassembly up to this point
void spirv_disasm_print(const usse::SpirvCode &spirv_binary, std::string *spirv_dump = nullptr);

// the returned object will only have its glsl or spirv field non-empty depending on the target
GeneratedShader convert_gxp(const SceGxmProgram &program, const std::string &shader_hash, const FeatureState &features, const Target target, const Hints &hints, bool maskupdate = false,
    bool force_shader_debug = false, const std::function<bool(const std::string &ext, const std::string &dump)> &dumper = nullptr);

// The locations of the inputs a fragment program interpolates, in order, but its position. Empty when it takes
// the coordinate of a point sprite, or more than MAX_VITA_ITERATORS inputs, for which there are no corners.
std::vector<uint32_t> get_vita_iterator_locations(const SceGxmProgram &fragment_program);
// The geometry shader for the triangles of a fragment shader taking the inputs at these locations, which it passes
// on, as GLSL for OpenGL or else as SPIR-V. With corners, it gives the value of each input at the corners of the
// triangle, and with depth, what the fragment shader computes the depth of a Vita from (see VITA_DEPTH_LOCATIONS).
// With window_depth, it also passes on the depth of the OpenGL depth replacement, and with point_size the size of a
// point, which a geometry shader of Vulkan has to (see FeatureState::support_geometry_point_size).
GeneratedShader create_vita_iterator_geometry_shader(const std::vector<uint32_t> &locations, bool corners, bool depth, bool window_depth, bool point_size, Target target);
// The locations of all the inputs a fragment program interpolates, in order, but its position
std::vector<uint32_t> get_fragment_input_locations(const SceGxmProgram &fragment_program);
// The geometry shader that turns each line into the quad its pixels are picked from, passing on these inputs. With
// corners, which is when get_vita_iterator_locations has locations for the fragment program, it gives the value of
// each input at the corners of a triangle along the line (see VITA_LINE_CORNERS_BASE_LOCATION).
GeneratedShader create_vita_line_geometry_shader(const std::vector<uint32_t> &locations, bool corners, bool window_depth, Target target);

usse::SpirvCode create_mask_test_shader();
// The fragment shader of the lines drawn without a fragment program, which picks the pixels of a Vita (see
// VITA_LINE_LOCATION), and tests the mask with mask_test
usse::SpirvCode create_vita_line_fragment_shader(bool mask_test);
// The fragment shader of the triangles drawn without a fragment program, which writes the depth a Vita computes
// for their pixels (see VITA_DEPTH_LOCATIONS), after testing the mask with mask_test
usse::SpirvCode create_vita_depth_fragment_shader(bool mask_test);

void convert_gxp_to_glsl_from_filepath(const std::string &shader_filepath_utf8);

} // namespace shader

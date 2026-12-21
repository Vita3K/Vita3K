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

#include <bitset>
#include <string>
#include <vector>

namespace shader {

static constexpr int COLOR_ATTACHMENT_TEXTURE_SLOT_IMAGE = 0;
static constexpr int MASK_TEXTURE_SLOT_IMAGE = 1;
static constexpr int COLOR_ATTACHMENT_RAW_TEXTURE_SLOT_IMAGE = 3;
// texture unit of the mask in OpenGL SPIR-V shaders, after the fragment and vertex textures
static constexpr int MASK_TEXTURE_SLOT_SAMPLER = 32;
static constexpr uint32_t CURRENT_VERSION = 28;
// fragment shader using the rendering surface as a storage image (because of shader interlock) have a line
// layout (constant_id = GAMMA_CORRECTION_SPECIALIZATIO_ID) const bool is_srgb = false;
// Setting this constant to true performs gamma correction in the shader
static constexpr uint32_t GAMMA_CORRECTION_SPECIALIZATION_ID = 0;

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

    // we need to have the texture formats of the sampled textures in two cases:
    // - when doing dependent texture queries with unknown format we need to know the format
    // - when sampling, we need to know the component count of a texture
    SceGxmTextureFormat vertex_textures[SCE_GXM_MAX_TEXTURE_UNITS];
    SceGxmTextureFormat fragment_textures[SCE_GXM_MAX_TEXTURE_UNITS];
};

// The hints whose value changes what convert_gxp generates for a program, besides the ones the renderer
// keys already (the attributes of a vertex program, gl_depth_replacement and the mask). A shader is kept
// for each value of them, so a translation that reads another hint must add it here.
// The formats of the sampled textures are read too, but only to choose the sampled type and they are not keyed.
struct HintUsage {
    // the color format of the surface
    bool color_format = false;
    // the formats of these fragment texture units
    std::bitset<SCE_GXM_MAX_TEXTURE_UNITS> fragment_textures;

    bool any() const {
        return color_format || fragment_textures.any();
    }
    // as stored in the shader cache records
    uint32_t to_u32() const {
        return (color_format ? 1u : 0u) | (static_cast<uint32_t>(fragment_textures.to_ulong()) << 16);
    }
    static HintUsage from_u32(uint32_t value) {
        HintUsage usage;
        usage.color_format = value & 1;
        usage.fragment_textures = value >> 16;
        return usage;
    }
    bool operator==(const HintUsage &) const = default;
};

HintUsage get_hint_usage(const SceGxmProgram &program);

struct GeneratedShader {
    std::string glsl;
    usse::SpirvCode spirv;
};

// Dump generated SPIR-V disassembly up to this point
void spirv_disasm_print(const usse::SpirvCode &spirv_binary, std::string *spirv_dump = nullptr);

// the returned object will only have its glsl or spirv field non-empty depending on the target
GeneratedShader convert_gxp(const SceGxmProgram &program, const std::string &shader_hash, const FeatureState &features, const Target target, const Hints &hints, bool maskupdate = false,
    bool force_shader_debug = false, const std::function<bool(const std::string &ext, const std::string &dump)> &dumper = nullptr);

usse::SpirvCode create_mask_test_shader();
usse::SpirvCode create_visibility_reduce_shader();

void convert_gxp_to_glsl_from_filepath(const std::string &shader_filepath_utf8);

} // namespace shader

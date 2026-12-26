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
#include <shader/spirv_recompiler.h>
#include <util/fs.h>
#include <util/hash.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct SceGxmProgram;
struct FeatureState;
struct MemState;

namespace renderer {

struct Context;
struct ShadersHash;
struct State;

// A program is translated again for textures with another type or number of components, see shader::Hints.
// Sets the hashes of the record to those of the shaders for the programs and textures of the next draw.
void update_shader_hashes(Context &context, const MemState &mem);

// Keep generated depth-replacement variants distinct in memory and on disk.
Sha256Hash get_depth_variant_hash(const Sha256Hash &hash, bool replacement);
// Keep the fragment shaders which blend (see shader::Hints::shader_blend) distinct in memory and on disk. They are made for the
// base format of the color surface (SceGxmColorBaseFormat): which clamp and rounding they apply to the source depends on it.
Sha256Hash get_blend_variant_hash(const Sha256Hash &hash, uint32_t shader_blend, SceGxmColorFormat color_format);
// the hash of the variant of a fragment shader that interpolates from the corners of the triangle
Sha256Hash get_iterator_variant_hash(const Sha256Hash &hash, bool vita_iterators);
// the fragment shaders which pick the pixels of lines are variants of the program too
Sha256Hash get_line_variant_hash(const Sha256Hash &hash, bool vita_lines);
// and those which write the depth a Vita computes (see shader::Hints::vita_depth)
Sha256Hash get_vita_depth_variant_hash(const Sha256Hash &hash, bool vita_depth);

// What a shader was translated from. The cache keeps it next to the generated shaders, so that a
// backend can translate the shaders the other one listed in the manifest before the game loads them.
struct ShaderRecord {
    std::vector<uint8_t> program;
    std::vector<SceGxmVertexAttribute> attributes;
    // attributes points to the member above, the variant flags are cleared
    shader::Hints hints{};
    bool maskupdate = false;

    const SceGxmProgram &get_program() const {
        return *reinterpret_cast<const SceGxmProgram *>(program.data());
    }
};

// Shaders.
// The manifest is shared by both backends. Reading it removes the generated shaders which are outdated.
bool get_shaders_cache_hashs(State &renderer);
void save_shaders_cache_hashs(State &renderer, std::vector<ShadersHash> &shaders_cache_hashs);
// Returns nullptr when the shader has no valid record. The hash is one of update_shader_hashes.
std::unique_ptr<ShaderRecord> load_shader_record(const fs::path &shader_cache_path, const Sha256Hash &hash);
// Saves the record of a shader that is listed but not translated, so that the other backend can translate it
void save_untranslated_shader_record(const fs::path &shader_cache_path, const SceGxmProgram &program, const shader::Hints &hints, bool maskupdate);
std::string load_glsl_shader(const SceGxmProgram &program, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache);
std::vector<uint32_t> load_spirv_shader(const SceGxmProgram &program, const FeatureState &features, bool is_vulkan, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache);
std::string pre_load_shader_glsl(const fs::path &shader_path);
std::vector<uint32_t> pre_load_shader_spirv(const fs::path &shader_path);

} // namespace renderer

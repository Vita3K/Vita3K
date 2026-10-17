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

#include <array>
#include <bitset>
#include <optional>
#include <string>

struct EmuEnvState;
struct GxmState;
struct MemState;
struct SceGxmRenderTarget;
template <typename T>
class Ptr;

namespace gxm {
// Depth/stencil.
inline bool is_float_depth_format(SceGxmDepthStencilFormat format) {
    return format == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32 || format == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32_S8
        || format == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M || format == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8;
}

// Color.
SceGxmColorBaseFormat get_base_format(SceGxmColorFormat src);
size_t bits_per_pixel(SceGxmColorBaseFormat base_format);
size_t get_stride_in_bytes(const SceGxmColorFormat src, const std::size_t stride_in_pixels);

// Textures.
uint32_t get_width(const SceGxmTexture &texture);
uint32_t get_height(const SceGxmTexture &texture);
SceGxmTextureFormat get_format(const SceGxmTexture &texture);
SceGxmTextureBaseFormat get_base_format(SceGxmTextureFormat src);
uint32_t get_num_components(SceGxmTextureBaseFormat fmt);
std::pair<uint32_t, uint32_t> get_block_size(SceGxmTextureBaseFormat base_format);
uint32_t get_stride_in_bytes(const SceGxmTexture &texture);
uint32_t bits_per_pixel(SceGxmTextureBaseFormat base_format);
bool is_bcn_format(SceGxmTextureBaseFormat base_format);
bool is_pvrt_format(SceGxmTextureBaseFormat base_format);
bool is_etc_format(SceGxmTextureBaseFormat base_format);
bool is_block_compressed_format(SceGxmTextureBaseFormat base_format);
bool is_paletted_format(SceGxmTextureBaseFormat base_format);
bool is_yuv_format(SceGxmTextureBaseFormat base_format);
bool copy_guest_texture(MemState &mem, uint32_t textures, uint32_t index, uint32_t source);
uint32_t attribute_format_size(SceGxmAttributeFormat format);
bool is_stream_instancing(SceGxmIndexSource source);
// The format of a texture that reads the pixels of a color surface
SceGxmTextureFormat get_texture_format(SceGxmColorFormat format);
// The color format with the pixels of a texture format, if there is one
std::optional<SceGxmColorBaseFormat> get_color_format(SceGxmTextureBaseFormat format);
enum class GuestVertexStreamResult { success,
    invalid_index,
    invalid_pointer };
GuestVertexStreamResult set_guest_vertex_stream(MemState &mem, uint32_t stream_array, uint32_t stream_count, uint32_t stream_index, uint32_t stream_data);
bool convert_color_format_to_texture_format(SceGxmColorFormat format, SceGxmTextureFormat &dest_format);

// Transfer
uint32_t get_bits_per_pixel(SceGxmTransferFormat Format);

void destroy_all_contexts(EmuEnvState &emuenv, bool force_backend_destroy);
void destroy_all_render_targets(EmuEnvState &emuenv, bool force_backend_destroy);
void destroy_process_mappings(EmuEnvState &emuenv);
void shutdown(EmuEnvState &emuenv);
void init_compat_mask(EmuEnvState &emuenv, SceUID thread_id);
void invalidate_sync_objects(GxmState &gxm);
SceInt32 terminate_secondary_process_gxm(EmuEnvState &emuenv, MemState &mem, SceUID caller_id);
SceInt32 sce_gxm_create_render_target(EmuEnvState &emuenv, SceUID thread_id, Ptr<const SceGxmRenderTargetParams> params, Ptr<SceGxmRenderTarget> *renderTarget, bool internal_api, const char *export_name);
SceInt32 sce_gxm_get_render_target_mem_size(EmuEnvState &emuenv, SceUID thread_id, Ptr<const SceGxmRenderTargetParams> params, Ptr<uint32_t> hostMemSize, bool internal_api, const char *export_name);
bool sce_gxm_rendering_context_is_within_scene(EmuEnvState &emuenv, SceUID thread_id);
bool sce_gxm_sync_object_is_within_scene(GxmState &gxm, Ptr<SceGxmSyncObject> syncObject);
} // namespace gxm

namespace gxp {
enum class ParameterLookupResult { found,
    out_of_range,
    invalid };
ParameterLookupResult get_guest_program_parameter(MemState &mem, Ptr<const SceGxmProgram> program, uint32_t index, Ptr<SceGxmProgramParameter> &result);
ParameterLookupResult find_guest_parameter_by_semantic(MemState &mem, Ptr<const SceGxmProgram> program,
    SceGxmParameterSemantic semantic, uint32_t index, Ptr<SceGxmProgramParameter> &result);
bool get_guest_parameter_name(MemState &mem, Ptr<const SceGxmProgramParameter> parameter, Ptr<const char> &result);

// Used to map GXM program parameters to GLSL data types
enum class GenericParameterType {
    Scalar,
    Vector,
    Matrix,
    Array
};

using GxmVertexOutputTexCoordInfos = std::array<uint8_t, 10>;

void log_parameter(const SceGxmProgramParameter &parameter);

/**
 * \brief If parameter belongs in a struct, returns the struct field name only
 */
std::string parameter_name(const SceGxmProgramParameter &parameter);

/**
 * \brief If parameter belongs in a struct, returns the struct name only
 */
std::string parameter_struct_name(const SceGxmProgramParameter &parameter);
GenericParameterType parameter_generic_type(const SceGxmProgramParameter &parameter);
/**
 * \return SceGxmVertexProgramOutput (bitfield)
 */
SceGxmVertexProgramOutputs get_vertex_outputs(const SceGxmProgram &program, GxmVertexOutputTexCoordInfos *coord_infos = nullptr);
SceGxmFragmentProgramInputs get_fragment_inputs(const SceGxmProgram &program);

int get_parameter_type_size(const SceGxmParameterType type);
int get_num_32_bit_components(const SceGxmParameterType type, const uint16_t num_comp);
bool has_attribute_symbols(const SceGxmProgram &program);
bool is_attribute_used(const SceGxmProgram &program, const SceGxmProgramParameter &parameter);

const SceGxmProgramParameterContainer *get_container_by_index(const SceGxmProgram &program, const std::uint16_t idx);
const char *get_container_name(const std::uint16_t idx);

int get_uniform_buffer_base(const SceGxmProgram &program, const SceGxmProgramParameter &parameter);

using TextureInfo = std::bitset<SCE_GXM_MAX_TEXTURE_UNITS>;
TextureInfo get_textures_used(const SceGxmProgram &program_gxp);

} // namespace gxp

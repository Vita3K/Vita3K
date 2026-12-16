// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// Copyright (c) 2002-2011 The ANGLE Project Authors.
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

#include <shader/spirv_recompiler.h>
#include <shader/uniform_block.h>
#include <shader/usse_disasm.h>
#include <shader/usse_program_analyzer.h>
#include <shader/usse_utilities.h>
#include <shader/vita_clip.h>
#include <shader/vita_depth.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/gxp_parser.h>
#include <shader/usse_translator_entry.h>
#include <shader/usse_translator_types.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/overloaded.h>

#include <SPIRV/SpvBuilder.h>
#include <SPIRV/disassemble.h>
#include <spirv_glsl.hpp>

#include <algorithm>
#include <bit>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <sstream>
#include <utility>
#include <vector>

static constexpr bool LOG_SHADER_CODE = false;
static constexpr bool DUMP_SPIRV_BINARIES = false;

using namespace shader::usse;

namespace shader {

// **************
// * Constants *
// **************

static constexpr int REG_PA_COUNT = 32 * 4;
static constexpr int REG_SA_COUNT = 32 * 4;
static constexpr int REG_I_COUNT = 3 * 4;
static constexpr int REG_TEMP_COUNT = 20 * 4;
static constexpr int REG_INDEX_COUNT = 2 * 4;
static constexpr int REG_PRED_COUNT = 4 * 4;
static constexpr int REG_O_COUNT = 20 * 4;

// **************
// * Prototypes *
// **************

static spv::Id get_type_fallback(spv::Builder &b);

// ******************
// * Helper structs *
// ******************

// Keeps track of current struct declaration
// TODO: Handle struct arrays and multiple struct instances.
//       The current (and the former) approach is quite naive, in that it assumes:
//           1) there is only one struct instance per declared struct
//           2) there are no struct array instances
struct StructDeclContext {
    std::string name;
    usse::RegisterBank reg_type = usse::RegisterBank::INVALID;
    std::vector<spv::Id> field_ids;
    std::vector<std::string> field_names; // count must be equal to `field_ids`
    bool is_interface_block{ false };

    bool empty() const { return name.empty(); }
    void clear() { *this = {}; }
};

// TODO do we need this? This is made to avoid spir-v validation error regarding interface variables
struct VarToReg {
    spv::Id var;
    bool pa; // otherwise sa
    uint32_t offset;
    uint32_t size;
    DataType dtype;
    bool convert_to_float; // is the the an integer that has to be seen as a float?
};

struct TranslationState {
    std::string hash;
    spv::Id last_frag_data_id = spv::NoResult;
    spv::Id color_attachment_id = spv::NoResult;
    spv::Id color_attachment_raw_id = spv::NoResult;
    spv::Id mask_id = spv::NoResult;
    bool mask_is_sampled = false;
    spv::Id frag_coord_id = spv::NoResult;
    spv::Id window_depth_id = spv::NoResult;
    spv::Id default_frag_depth_id = spv::NoResult;
    // what the fragment shader computes the depth of a Vita from (see VITA_DEPTH_LOCATIONS)
    std::array<spv::Id, 3> vita_depth_ids{};
    spv::Id front_facing_id = spv::NoResult;
    spv::Id render_info_id = spv::NoResult;
    // the color of the surface before the draw, for the shader to blend with (see Hints::shader_blend)
    spv::Id blend_dst_id = spv::NoResult;
    std::vector<VarToReg> var_to_regs;
    std::vector<spv::Id> interfaces;
    bool is_maskupdate = false;
    bool is_fragment = false;
    bool is_target_glsl = false;
    bool is_vulkan = false;
    spv::ImageFormat image_storage_format = spv::ImageFormat::ImageFormatUnknown;
    const Hints *hints = nullptr;
};

struct VertexProgramOutputProperties {
    std::string name;
    std::uint32_t component_count{};
    std::uint32_t location{};
};

// Not ordered by enum value: FOG must come after COLOR
using VertexProgramOutputPropertiesMap = std::vector<std::pair<SceGxmVertexProgramOutputs, VertexProgramOutputProperties>>;

// ******************************
// * Functions (implementation) *
// ******************************

static void discard_masked_fragments(spv::Builder &b, const TranslationState &translate_state);

// the shader reads and writes gamma corrected surfaces through images, which do no sRGB conversion
static spv::Id get_is_srgb(spv::Builder &b, const SpirvShaderParameters &parameters, const TranslationState &translate_state) {
    if (translate_state.is_vulkan)
        return parameters.is_srgb_constant;

    // OpenGL has no specialization constant, the flag is in the render info block
    const spv::Id is_srgb = utils::create_access_chain(b, spv::StorageClassUniform, translate_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_is_srgb) });
    return b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), b.createLoad(is_srgb, spv::NoPrecision), b.makeFloatConstant(0.5f));
}

// the exact sRGB curve, which the surfaces are written and sampled with elsewhere
static spv::Id srgb_to_linear(spv::Builder &b, const spv::Id std_builtins, const spv::Id rgb) {
    const spv::Id v3 = b.makeVectorType(b.makeFloatType(32), 3);
    const spv::Id linear_part = b.createBinOp(spv::OpFDiv, v3, rgb, utils::make_uniform_vector_from_type(b, v3, 12.92f));
    const spv::Id shifted = b.createBinOp(spv::OpFDiv, v3, b.createBinOp(spv::OpFAdd, v3, rgb, utils::make_uniform_vector_from_type(b, v3, 0.055f)), utils::make_uniform_vector_from_type(b, v3, 1.055f));
    const spv::Id curve_part = b.createBuiltinCall(v3, std_builtins, GLSLstd450Pow, { shifted, utils::make_uniform_vector_from_type(b, v3, 2.4f) });
    const spv::Id is_linear = b.createBinOp(spv::OpFOrdLessThanEqual, b.makeVectorType(b.makeBoolType(), 3), rgb, utils::make_uniform_vector_from_type(b, v3, 0.04045f));
    return b.createTriOp(spv::OpSelect, v3, is_linear, linear_part, curve_part);
}

static spv::Id linear_to_srgb(spv::Builder &b, const spv::Id std_builtins, const spv::Id rgb) {
    const spv::Id v3 = b.makeVectorType(b.makeFloatType(32), 3);
    const spv::Id linear_part = b.createBinOp(spv::OpFMul, v3, rgb, utils::make_uniform_vector_from_type(b, v3, 12.92f));
    const spv::Id powed = b.createBuiltinCall(v3, std_builtins, GLSLstd450Pow, { rgb, utils::make_uniform_vector_from_type(b, v3, 1.0f / 2.4f) });
    const spv::Id curve_part = b.createBinOp(spv::OpFSub, v3, b.createBinOp(spv::OpFMul, v3, powed, utils::make_uniform_vector_from_type(b, v3, 1.055f)), utils::make_uniform_vector_from_type(b, v3, 0.055f));
    const spv::Id is_linear = b.createBinOp(spv::OpFOrdLessThanEqual, b.makeVectorType(b.makeBoolType(), 3), rgb, utils::make_uniform_vector_from_type(b, v3, 0.0031308f));
    return b.createTriOp(spv::OpSelect, v3, is_linear, linear_part, curve_part);
}

static spv::Id create_array_if_needed(spv::Builder &b, const spv::Id param_id, const Input &input, const uint32_t explicit_array_size = 0) {
    // disabled
    return param_id;

    const auto array_size = explicit_array_size == 0 ? input.array_size : explicit_array_size;
    if (array_size > 1) {
        const auto array_size_id = b.makeUintConstant(array_size);
        return b.makeArrayType(param_id, array_size_id, 0);
    }
    return param_id;
}

static spv::Id get_type_basic(spv::Builder &b, const Input &input) {
    switch (input.type) {
        // clang-format off
    case DataType::C10:
    case DataType::F16:
    case DataType::F32:
         return b.makeFloatType(32);

    case DataType::UINT8:
    case DataType::UINT16:
    case DataType::UINT32:
        return b.makeUintType(32);

    case DataType::INT8:
    case DataType::INT16:
    case DataType::INT32:
        return b.makeIntType(32);

    // clang-format on
    default: {
        LOG_ERROR("Unsupported parameter type 0x{:0X} used in shader.", fmt::underlying(input.type));
        return get_type_fallback(b);
    }
    }
}

static spv::Id get_type_fallback(spv::Builder &b) {
    return b.makeFloatType(32);
}

static spv::Id get_type_scalar(spv::Builder &b, const Input &input) {
    spv::Id param_id = get_type_basic(b, input);
    param_id = create_array_if_needed(b, param_id, input);
    return param_id;
}

static spv::Id get_type_vector(spv::Builder &b, const Input &input) {
    if (input.component_count == 1) {
        return get_type_scalar(b, input);
    }
    spv::Id param_id = get_type_basic(b, input);
    param_id = b.makeVectorType(param_id, input.component_count);

    return param_id;
}

static spv::Id get_type_array(spv::Builder &b, const Input &input) {
    spv::Id param_id = get_type_basic(b, input);
    if (input.component_count > 1) {
        param_id = b.makeVectorType(param_id, input.component_count);
    }

    // TODO: Stride
    param_id = b.makeArrayType(param_id, b.makeUintConstant(input.array_size), 1);

    return param_id;
}

static spv::Id get_param_type(spv::Builder &b, const Input &input) {
    switch (input.generic_type) {
    case GenericType::SCALER:
        return get_type_scalar(b, input);
    case GenericType::VECTOR:
        return get_type_vector(b, input);
    case GenericType::ARRAY:
        return get_type_array(b, input);
    default:
        return get_type_fallback(b);
    }
}

static spv::StorageClass reg_type_to_spv_storage_class(usse::RegisterBank reg_type) {
    switch (reg_type) {
    case usse::RegisterBank::TEMP:
        return spv::StorageClassPrivate;
    case usse::RegisterBank::PRIMATTR:
        return spv::StorageClassInput;
    case usse::RegisterBank::OUTPUT:
        return spv::StorageClassOutput;
    case usse::RegisterBank::SECATTR:
        return spv::StorageClassUniformConstant;
    case usse::RegisterBank::FPINTERNAL:
        return spv::StorageClassPrivate;

    case usse::RegisterBank::SPECIAL: break;
    case usse::RegisterBank::GLOBAL: break;
    case usse::RegisterBank::FPCONSTANT: break;
    case usse::RegisterBank::IMMEDIATE: break;
    case usse::RegisterBank::INDEX: break;
    case usse::RegisterBank::INDEXED1: break;
    case usse::RegisterBank::INDEXED2: break;

    case usse::RegisterBank::MAXIMUM:
    case usse::RegisterBank::INVALID:
    default:
        return spv::StorageClassMax;
    }

    LOG_WARN("Unsupported reg_type {}", static_cast<uint32_t>(reg_type));
    return spv::StorageClassMax;
}

static spv::Id create_param_sampler(spv::Builder &b, const std::string &name, const spv::Dim dim_type) {
    spv::Id sampled_type = b.makeFloatType(32);
    spv::Id image_type = b.makeImageType(sampled_type, dim_type, false, false, false, 1, spv::ImageFormatUnknown);
    spv::Id sampled_image_type = b.makeSampledImageType(image_type);
    return b.createVariable(spv::NoPrecision, spv::StorageClassUniformConstant, sampled_image_type, name.c_str());
}

static spv::Id create_input_variable(spv::Builder &b, SpirvShaderParameters &parameters, utils::SpirvUtilFunctions &utils, const FeatureState &features, const TranslationState &translation_state, const char *name, const RegisterBank bank, const std::uint32_t offset, spv::Id type, const std::uint32_t size, spv::Id force_id = spv::NoResult, DataType dtype = DataType::F32, bool convert_to_float = false) {
    uint32_t total_var_comp = size;
    spv::Id var = !force_id ? (b.createVariable(spv::NoPrecision, reg_type_to_spv_storage_class(bank), type, name)) : force_id;
    Operand dest;
    dest.bank = bank;
    dest.num = offset;
    dest.type = dtype;

    Imm4 dest_mask = 0b1111;

    auto get_dest_mask = [&]() {
        switch (total_var_comp) {
        case 1:
            dest_mask = 0b1;
            break;

        case 2:
            dest_mask = 0b11;
            break;

        case 3:
            dest_mask = 0b111;
            break;

        default:
            break;
        }
    };

    bool is_4th_component_1 = false;

    if (total_var_comp != 1 && b.isArrayType(b.getContainedTypeId(b.getTypeId(var)))) {
        spv::Id arr_type = b.getContainedTypeId(b.getTypeId(var));
        spv::Id comp_type = b.getContainedTypeId(arr_type);
        total_var_comp = b.getNumTypeComponents(comp_type);

        // Reget the mask
        get_dest_mask();

        for (auto i = 0; i < b.getNumTypeComponents(arr_type); i++) {
            spv::Id elm = b.createOp(spv::OpAccessChain, b.makePointer(spv::StorageClassInput, comp_type),
                { var, b.makeIntConstant(i) });
            utils::store(b, parameters, utils, features, dest, b.createLoad(elm, spv::NoPrecision), dest_mask, 0 + i * 4);
        }
    } else {
        get_dest_mask();

        if (!b.isConstant(var)) {
            if (b.isPointer(var))
                var = b.createLoad(var, spv::NoPrecision);
            var = utils::finalize(b, var, var, SWIZZLE_CHANNEL_4_DEFAULT, b.makeIntConstant(0), dest_mask);

            if (!features.support_rgb_attributes && !translation_state.is_fragment && bank == RegisterBank::PRIMATTR && dest_mask == 0b1111) {
                // if the vertex input was rgb, the alpha component must be set to 1,
                // however it will be set to whatever is in memory after the blue component
                for (const auto &attribute : *translation_state.hints->attributes) {
                    if (attribute.regIndex == offset) {
                        is_4th_component_1 = (attribute.componentCount == 3);
                        break;
                    }
                }
            }
        }

        if (is_integer_data_type(dest.type)) {
            if (b.isFloatType(utils::unwrap_type(b, b.getTypeId(var)))) {
                var = utils::convert_to_int(b, utils, var, dest.type, true);
            } else if (convert_to_float) {
                var = utils::convert_to_float(b, utils, var, dest.type, false);
                dest.type = (dest.type == DataType::INT32 || dest.type == DataType::UINT32) ? DataType::F32 : DataType::F16;
            }
        }

        if (is_4th_component_1) {
            // set the 4th component to 1, because it's what the shader is expecting it to be
            const spv::Id comp_type = utils::unwrap_type(b, b.getTypeId(var));
            const spv::Id one = utils::make_uniform_vector_from_type(b, comp_type, 1);
            var = b.createVectorInsertDynamic(var, b.getTypeId(var), one, b.makeUintConstant(3));
        }

        utils::store(b, parameters, utils, features, dest, var, dest_mask, 0);
    }

    return var;
}

static spv::Id create_builtin_sampler(spv::Builder &b, const FeatureState &features, TranslationState &translation_state, const std::string &name) {
    spv::Id sampled_type = b.makeFloatType(32);

    // 2 = storage image
    int sampled = 2;

    spv::ImageFormat format = translation_state.image_storage_format;
    if (name == "f_mask")
        // f_mask is always rgba8
        format = spv::ImageFormat::ImageFormatRgba8;

    spv::Id image_type = b.makeImageType(sampled_type, spv::Dim2D, false, false, false, sampled, format);
    spv::Id sampler = b.createVariable(spv::NoPrecision, spv::StorageClassUniformConstant, image_type, name.c_str());
    if (name == "f_mask")
        b.addDecoration(sampler, spv::DecorationNonWritable);

    return sampler;
}

static spv::Id create_builtin_sampler_for_raw(spv::Builder &b, const FeatureState &features, TranslationState &translation_state, const std::string &name) {
    spv::Id ui32 = b.makeUintType(32);
    int sampled = 2;
    spv::ImageFormat img_format = spv::ImageFormatRgba16ui;

    spv::Id image_type = b.makeImageType(ui32, spv::Dim2D, false, false, false, sampled, img_format);
    spv::Id sampler = b.createVariable(spv::NoPrecision, spv::StorageClassUniformConstant, image_type, name.c_str());

    return sampler;
}

// The Vita interpolates to 16 significant bits, cut toward zero. Drop the 8 lower bits of the value, after a step up
// of 2^-21 so that a value the host computed a hair under its exact result is not cut a step lower
static spv::Id to_vita_interpolation_precision(spv::Builder &b, spv::Id value) {
    const spv::Id type = b.getTypeId(value);
    const int comp_count = b.getNumComponents(value);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id utype = comp_count > 1 ? b.makeVectorType(u32, comp_count) : u32;
    const spv::Id mask = b.makeUintConstant(0xFFFFFF00u);
    const spv::Id nudge = b.makeFloatConstant(1.0f + 0x1p-21f);
    value = comp_count > 1 ? b.createBinOp(spv::OpVectorTimesScalar, type, value, nudge) : b.createBinOp(spv::OpFMul, type, value, nudge);
    value = b.createUnaryOp(spv::OpBitcast, utype, value);
    value = b.createBinOp(spv::OpBitwiseAnd, utype, value, comp_count > 1 ? b.makeCompositeConstant(utype, std::vector<spv::Id>(comp_count, mask)) : mask);
    return b.createUnaryOp(spv::OpBitcast, type, value);
}

// The location of a fragment program input, from its id in the varyings, or 0 for the position and the sprite
// coordinate, which are not interpolated from the corners
static uint32_t vita_iterator_location(uint32_t input_id) {
    switch (input_id) {
    case 0xA000: return 1; // v_Color0
    case 0xB000: return 2; // v_Color1
    case 0xC000: return 3; // v_Fog
    default: return input_id <= 0x9000 ? 4 + input_id / 0x1000 : 0; // v_TexCoord0 to 9
    }
}

// The locations of the inputs a fragment program interpolates, in order, and whether it takes the coordinate of a point sprite
static std::vector<uint32_t> collect_input_locations(const SceGxmProgram &program, bool &point_sprite) {
    std::vector<uint32_t> locations;
    point_sprite = false;
    const auto add = [&](uint32_t location) {
        if (location != 0 && std::ranges::find(locations, location) == locations.end())
            locations.push_back(location);
    };
    const auto *varyings = program.vertex_varyings();
    const auto *descriptor = varyings->frag_attribute_descriptor();
    for (size_t i = 0; i < varyings->varyings_count; i++, descriptor++) {
        const uint32_t input_id = descriptor->attribute_info & 0x4000F000;
        if (input_id & 0x40000000) {
            point_sprite = true;
            continue;
        }
        if (input_id != 0xF000)
            add(vita_iterator_location(input_id));
        const uint32_t tex_coord_index = descriptor->attribute_info & 0x40F;
        if (tex_coord_index != 0xF && tex_coord_index != 0x400)
            add(4 + tex_coord_index);
    }
    std::ranges::sort(locations);
    return locations;
}

std::vector<uint32_t> get_vita_iterator_locations(const SceGxmProgram &program) {
    bool point_sprite;
    std::vector<uint32_t> locations = collect_input_locations(program, point_sprite);
    if (point_sprite || locations.size() > MAX_VITA_ITERATORS)
        return {};
    return locations;
}

std::vector<uint32_t> get_fragment_input_locations(const SceGxmProgram &program) {
    bool point_sprite;
    return collect_input_locations(program, point_sprite);
}

// Rounds the floats of value to 16 significant bits, to the nearest and to even on a tie
static spv::Id round_to_16_bits(spv::Builder &b, spv::Id value) {
    const spv::Id type = b.getTypeId(value);
    const int count = b.getNumComponents(value);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id utype = count > 1 ? b.makeVectorType(u32, count) : u32;
    const auto splat = [&](uint32_t c) {
        const spv::Id k = b.makeUintConstant(c);
        return count > 1 ? b.makeCompositeConstant(utype, std::vector<spv::Id>(count, k)) : k;
    };
    spv::Id bits = b.createUnaryOp(spv::OpBitcast, utype, value);
    const spv::Id odd = b.createBinOp(spv::OpBitwiseAnd, utype, b.createBinOp(spv::OpShiftRightLogical, utype, bits, splat(8)), splat(1));
    bits = b.createBinOp(spv::OpIAdd, utype, bits, b.createBinOp(spv::OpIAdd, utype, odd, splat(0x7F)));
    bits = b.createBinOp(spv::OpBitwiseAnd, utype, bits, splat(0xFFFFFF00u));
    return b.createUnaryOp(spv::OpBitcast, type, bits);
}

// Cuts the floats of value to 16 significant bits, toward zero
static spv::Id cut_to_16_bits(spv::Builder &b, spv::Id value) {
    const spv::Id type = b.getTypeId(value);
    const int count = b.getNumComponents(value);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id utype = count > 1 ? b.makeVectorType(u32, count) : u32;
    const spv::Id mask = b.makeUintConstant(0xFFFFFF00u);
    spv::Id bits = b.createUnaryOp(spv::OpBitcast, utype, value);
    bits = b.createBinOp(spv::OpBitwiseAnd, utype, bits, count > 1 ? b.makeCompositeConstant(utype, std::vector<spv::Id>(count, mask)) : mask);
    return b.createUnaryOp(spv::OpBitcast, type, bits);
}

// The corners of the triangle, which the geometry shader gives the fragment shader, to interpolate as a Vita does
struct VitaCorners {
    std::vector<uint32_t> locations;
    // the value of each input at each corner, then the position of each corner
    std::vector<std::array<spv::Id, 3>> values;
    std::array<spv::Id, 3> positions{};
    // with 64-bit integers, the value at the corner of the tile is computed as a Vita does it
    bool exact = false;
    // the table of the division with perspective
    VitaPerspectiveTables perspective_tables;
    // the reciprocal a Vita takes of the w of a corner (see create_vita_clip_reciprocal)
    VitaClipArithmetic clip_arithmetic;
    // What interpolate_at_vita_corners left for interpolate_like_vita. For each input: its value at the pixel without
    // perspective, and with it, and whether the one with perspective is the one of a Vita
    struct Interpolated {
        spv::Id value, divided, divides;
    };
    std::vector<Interpolated> interpolated;
    // whether the corners all have the same w, and whether the triangle is not a flat one
    spv::Id same_w = spv::NoResult, whole = spv::NoResult;
};

// A Vita interpolates an input over each 32x32 tile of the surface: from its value at the top left corner of
// the tile, and its slopes across and down (the slopes rounded to 16 significant bits, the value at the corner not),
// then it cuts the value to 16 significant bits. This does the same with the corners of the triangle, when they all
// have the same w, and with perspective when they do not. The corners are those of the triangle the guard band of a
// Vita left (see create_vita_iterator_geometry_shader).
//
// All the inputs are interpolated here, at once: what does not depend on the input is computed once, and what a Vita
// computes with integers for each float of each input is the body of one loop over these floats. Written out for each
// of them instead, the fragment shader of a program with three inputs is 300 KB of GLSL, which AMD's OpenGL driver
// takes 4 s to compile at the first draw (RX 9070 XT). The driver writes a function out wherever it is called, and
// a loop whose count it knows as well: the count is one it cannot know.
static void interpolate_at_vita_corners(spv::Builder &b, const utils::SpirvUtilFunctions &utils, const TranslationState &translation_state, VitaCorners &corners) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v2 = b.makeVectorType(f32, 2);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id boolean = b.makeBoolType();
    const spv::Id i32 = b.makeIntType(32);
    const auto x = [&](spv::Id v) { return b.createCompositeExtract(v, f32, 0); };
    const auto y = [&](spv::Id v) { return b.createCompositeExtract(v, f32, 1); };
    const auto w = [&](spv::Id v) { return b.createCompositeExtract(v, f32, 2); };
    // A host must not fuse a product with a sum: the difference of two equal products has to be 0, as on a Vita, where
    // the fused one is the rounding of a product, which gives a slope to a value that has none
    const auto exact = [&](spv::Id result) {
        b.addDecoration(result, spv::DecorationNoContraction);
        return result;
    };
    const auto mul = [&](spv::Id a, spv::Id c) { return exact(b.createBinOp(spv::OpFMul, f32, a, c)); };
    const auto sub = [&](spv::Id a, spv::Id c) { return exact(b.createBinOp(spv::OpFSub, f32, a, c)); };
    const auto scale = [&](spv::Id v, spv::Id k) { return exact(b.createBinOp(spv::OpVectorTimesScalar, v4, v, k)); };
    const auto add4 = [&](spv::Id a, spv::Id c) { return exact(b.createBinOp(spv::OpFAdd, v4, a, c)); };
    const auto sub4 = [&](spv::Id a, spv::Id c) { return exact(b.createBinOp(spv::OpFSub, v4, a, c)); };

    // the center of the pixel on the surface
    spv::Id res_multiplier = b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_res_multiplier) }), spv::NoPrecision);
    spv::Id pixel = b.createOp(spv::OpVectorShuffle, v2, { { true, b.createLoad(translation_state.frag_coord_id, spv::NoPrecision) }, { true, b.createLoad(translation_state.frag_coord_id, spv::NoPrecision) }, { false, 0 }, { false, 1 } });
    pixel = b.createBinOp(spv::OpVectorTimesScalar, v2, pixel, b.createBinOp(spv::OpFDiv, f32, b.makeFloatConstant(1.0f), res_multiplier));

    spv::Id p[3];
    for (int i = 0; i < 3; i++)
        p[i] = b.createLoad(corners.positions[i], spv::NoPrecision);
    // whether the corners all have the same w
    const spv::Id same_w = b.createBinOp(spv::OpLogicalAnd, boolean, b.createBinOp(spv::OpFOrdEqual, boolean, w(p[0]), w(p[1])), b.createBinOp(spv::OpFOrdEqual, boolean, w(p[1]), w(p[2])));
    const spv::Id d1x = sub(x(p[1]), x(p[0])), d1y = sub(y(p[1]), y(p[0]));
    const spv::Id d2x = sub(x(p[2]), x(p[0])), d2y = sub(y(p[2]), y(p[0]));
    const spv::Id det = sub(mul(d1x, d2y), mul(d1y, d2x));
    const spv::Id det4 = b.createCompositeConstruct(v4, { det, det, det, det });
    corners.same_w = same_w;
    corners.whole = b.createBinOp(spv::OpFOrdNotEqual, boolean, det, b.makeFloatConstant(0.0f));
    // the top left corner of the tile, and the value there
    const spv::Id thirty_two = b.makeFloatConstant(32.0f);
    const spv::Id tile = b.createBinOp(spv::OpVectorTimesScalar, v2, b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450Floor, { b.createBinOp(spv::OpVectorTimesScalar, v2, pixel, b.makeFloatConstant(1.0f / 32.0f)) }), thirty_two);
    // the value at the pixel of what has values at the corners, with the floats of the host
    const auto interpolate = [&](const std::array<spv::Id, 3> &corner_values) {
        const spv::Id du1 = sub4(corner_values[1], corner_values[0]), du2 = sub4(corner_values[2], corner_values[0]);
        const spv::Id slope_x = b.createBinOp(spv::OpFDiv, v4, sub4(scale(du1, d2y), scale(du2, d1y)), det4);
        const spv::Id slope_y = b.createBinOp(spv::OpFDiv, v4, sub4(scale(du2, d1x), scale(du1, d2x)), det4);
        const spv::Id across = round_to_16_bits(b, slope_x), down = round_to_16_bits(b, slope_y);
        const spv::Id at_tile = add4(corner_values[0], add4(scale(slope_x, sub(x(tile), x(p[0]))), scale(slope_y, sub(y(tile), y(p[0])))));
        // the value at the corner of the tile is not rounded: a PS Vita's captures (render_cull, render_texture_sampling) match without
        const spv::Id value = add4(at_tile, add4(scale(across, sub(x(pixel), x(tile))), scale(down, sub(y(pixel), y(tile)))));
        return cut_to_16_bits(b, value);
    };

    // With perspective, which is when the corners do not have the same w, a Vita interpolates the value over w, and
    // 1 / w, and divides one by the other at the pixel. Not with a corner behind the eye: the host clipped it
    spv::Id perspective = b.createUnaryOp(spv::OpLogicalNot, boolean, same_w);
    for (int i = 0; i < 3; i++)
        perspective = b.createBinOp(spv::OpLogicalAnd, boolean, perspective, b.createBinOp(spv::OpFOrdGreaterThan, boolean, w(p[i]), b.makeFloatConstant(0.0f)));
    const spv::Id perspective4 = b.createCompositeConstruct(b.makeVectorType(boolean, 4), { perspective, perspective, perspective, perspective });
    std::array<spv::Id, 3> over_w;
    // For the floats of the host, a value times 1 / w is cut toward zero, where the host rounds to the nearest: what is
    // left of the exact result tells when the host went away from zero, and the float before it is taken. Measured
    // on render_color_precision: rounded to the nearest, a pixel of its perspective capture and three of its nearclip
    // capture are one off. The integers of a Vita do not multiply by 1 / w at the corner (see create_vita_tile_weights)
    const auto toward_zero = [&](spv::Id type, int size, spv::Id rounded, spv::Id left) {
        const spv::Id itype = size == 1 ? i32 : b.makeVectorType(i32, size), btype = size == 1 ? boolean : b.makeVectorType(boolean, size);
        const spv::Id none = size == 1 ? b.makeFloatConstant(0.0f) : b.makeCompositeConstant(type, std::vector<spv::Id>(size, b.makeFloatConstant(0.0f)));
        const spv::Id one_less = size == 1 ? b.makeIntConstant(-1) : b.makeCompositeConstant(itype, std::vector<spv::Id>(size, b.makeIntConstant(-1)));
        const auto sign = [&](spv::Id v) { return b.createBuiltinCall(type, utils.std_builtins, GLSLstd450FSign, { v }); };
        const spv::Id away = b.createBinOp(spv::OpFOrdLessThan, btype, b.createBinOp(spv::OpFMul, type, sign(left), sign(rounded)), none);
        const spv::Id bits = b.createUnaryOp(spv::OpBitcast, itype, rounded);
        return b.createUnaryOp(spv::OpBitcast, type, b.createTriOp(spv::OpSelect, itype, away, b.createBinOp(spv::OpIAdd, itype, bits, one_less), bits));
    };
    for (int i = 0; i < 3; i++) {
        if (corners.exact) {
            // 1 / w itself comes from the reciprocal of the clipper, which is the exact one cut or one unit more
            over_w[i] = create_vita_clip_reciprocal(b, corners.clip_arithmetic, w(p[i]));
            continue;
        }
        // w is over 0 where this is used: 1 - w / w is left
        const spv::Id rounded = b.createBinOp(spv::OpFDiv, f32, b.makeFloatConstant(1.0f), w(p[i]));
        const spv::Id over = exact(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450Fma, { rounded, w(p[i]), b.makeFloatConstant(-1.0f) }));
        over_w[i] = toward_zero(f32, 1, rounded, b.createUnaryOp(spv::OpFNegate, f32, over));
    }
    const auto over_w_of = [&](spv::Id v, spv::Id k) {
        const spv::Id rounded = scale(v, k);
        return toward_zero(v4, 4, rounded, exact(b.createBuiltinCall(v4, utils.std_builtins, GLSLstd450Fma, { v, b.createCompositeConstruct(v4, { k, k, k, k }), b.createUnaryOp(spv::OpFNegate, v4, rounded) })));
    };

    // what is interpolated, at the corners and at the pixel: 1 / w, of which the first float is used, then each input
    const size_t count = corners.locations.size();
    const spv::Id zero = b.makeFloatConstant(0.0f);
    const auto alone = [&](spv::Id v) { return b.createCompositeConstruct(v4, { v, zero, zero, zero }); };
    std::vector<std::array<spv::Id, 3>> at_corners{ { alone(over_w[0]), alone(over_w[1]), alone(over_w[2]) } };
    // the inputs themselves: a Vita multiplies each by 1 / w times a weight, not by 1 / w (see create_vita_tile_weights)
    std::vector<std::array<spv::Id, 3>> inputs{ at_corners[0] };
    for (size_t k = 0; k < count; k++) {
        std::array<spv::Id, 3> over, input;
        for (int i = 0; i < 3; i++) {
            input[i] = b.createLoad(corners.values[k][i], spv::NoPrecision);
            over[i] = b.createTriOp(spv::OpSelect, v4, perspective4, over_w_of(input[i], over_w[i]), input[i]);
        }
        at_corners.push_back(over);
        inputs.push_back(input);
    }
    std::vector<spv::Id> at_pixel;
    for (const auto &corner_values : at_corners)
        at_pixel.push_back(interpolate(corner_values));

    if (corners.exact) {
        // with 64-bit integers: the value at the corner of the tile and the sum over the tile as a Vita computes them
        const auto to_int = [&](spv::Id v) { return b.createUnaryOp(spv::OpConvertFToS, i32, v); };
        const auto sixteenths = [&](spv::Id position, spv::Id origin) {
            return to_int(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450Round, { mul(sub(position, origin), b.makeFloatConstant(16.0f)) }));
        };
        std::array<spv::Id, 3> corner_x, corner_y;
        for (int i = 0; i < 3; i++) {
            corner_x[i] = sixteenths(x(p[i]), x(tile));
            corner_y[i] = sixteenths(y(p[i]), y(tile));
        }
        const VitaTileSetup setup = create_vita_tile_setup(b, utils.std_builtins, corner_x, corner_y);
        // the weights for 1 / w, and those for the inputs with perspective
        const VitaTileWeights weights_alone = create_vita_tile_weights(b, utils.std_builtins, setup, nullptr);
        const VitaTileWeights weights_over_w = create_vita_tile_weights(b, utils.std_builtins, setup, &over_w);
        const spv::Id dx = to_int(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450Floor, { sub(x(pixel), x(tile)) }));
        const spv::Id dy = to_int(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450Floor, { sub(y(pixel), y(tile)) }));
        // the pixels of an upscaled surface are not those of a Vita
        spv::Id native = b.createBinOp(spv::OpFOrdEqual, boolean, res_multiplier, b.makeFloatConstant(1.0f));
        // and the corners have to be near enough for the integers
        for (int i = 0; i < 3; i++) {
            for (const spv::Id distance : { sub(x(p[i]), x(tile)), sub(y(p[i]), y(tile)) })
                native = b.createBinOp(spv::OpLogicalAnd, boolean, native, b.createBinOp(spv::OpFOrdLessThan, boolean, b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FAbs, { distance }), b.makeFloatConstant(32768.0f)));
        }

        // the floats: the first of 1 / w, then the four of each input
        std::array<std::vector<spv::Id>, 3> corner_floats;
        std::vector<spv::Id> pixel_floats;
        for (size_t k = 0; k < at_corners.size(); k++) {
            for (int c = 0; c < (k == 0 ? 1 : 4); c++) {
                for (int i = 0; i < 3; i++)
                    corner_floats[i].push_back(b.createCompositeExtract(inputs[k][i], f32, c));
                pixel_floats.push_back(b.createCompositeExtract(at_pixel[k], f32, c));
            }
        }
        const int total = static_cast<int>(pixel_floats.size());
        const spv::Id floats_type = b.makeArrayType(f32, b.makeUintConstant(total), 0);
        const auto filled = [&](const std::vector<spv::Id> &floats, const char *name) {
            const spv::Id var = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, floats_type, name);
            b.createStore(b.createCompositeConstruct(floats_type, floats), var);
            return var;
        };
        const std::array<spv::Id, 3> at_corner{ filled(corner_floats[0], "vita_at_corner0"), filled(corner_floats[1], "vita_at_corner1"), filled(corner_floats[2], "vita_at_corner2") };
        // the floats at the pixel: those of the host, which stay where a Vita's are not computed
        const spv::Id at_pixels = filled(pixel_floats, "vita_at_pixel");
        const auto element = [&](spv::Id array, spv::Id index) { return utils::create_access_chain(b, spv::StorageClassFunction, array, { index }); };
        // the count of the loop, which is total: the multiplier is over 0
        const spv::Id end = b.createBinOp(spv::OpIAdd, i32, b.makeIntConstant(total), to_int(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMin, { zero, res_multiplier })));
        const spv::Id iterator = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, i32, "vita_float");
        auto &loop = b.makeNewLoop();
        b.createStore(b.makeIntConstant(0), iterator);
        b.createBranch(true, &loop.head);
        b.setBuildPoint(&loop.head);
        const spv::Id more = b.createBinOp(spv::OpSLessThan, boolean, b.createLoad(iterator, spv::NoPrecision), end);
        b.createLoopMerge(&loop.merge, &loop.continue_target, spv::LoopControlMaskNone, {});
        b.createConditionalBranch(more, &loop.body, &loop.merge);
        b.setBuildPoint(&loop.body);
        {
            const spv::Id index = b.createLoad(iterator, spv::NoPrecision);
            std::array<spv::Id, 3> values;
            for (int i = 0; i < 3; i++)
                values[i] = b.createLoad(element(at_corner[i], index), spv::NoPrecision);
            spv::Id valid = spv::NoResult;
            // 1 / w is the first float
            const spv::Id times_w = b.createBinOp(spv::OpLogicalAnd, boolean, perspective, b.createBinOp(spv::OpSGreaterThan, boolean, index, b.makeIntConstant(0)));
            const VitaTileWeights weights = select_vita_tile_weights(b, times_w, weights_over_w, weights_alone);
            const spv::Id exact_value = create_vita_tile_value(b, utils.std_builtins, setup, weights, values, dx, dy, valid);
            const spv::Id target = element(at_pixels, index);
            b.createStore(b.createTriOp(spv::OpSelect, f32, b.createBinOp(spv::OpLogicalAnd, boolean, valid, native), exact_value, b.createLoad(target, spv::NoPrecision)), target);
        }
        b.createBranch(true, &loop.continue_target);
        b.setBuildPoint(&loop.continue_target);
        b.createStore(b.createBinOp(spv::OpIAdd, i32, b.createLoad(iterator, spv::NoPrecision), b.makeIntConstant(1)), iterator);
        b.createBranch(true, &loop.head);
        b.setBuildPoint(&loop.merge);
        b.closeLoop();

        const auto float_at = [&](int index) { return b.createLoad(element(at_pixels, b.makeIntConstant(index)), spv::NoPrecision); };
        at_pixel[0] = alone(float_at(0));
        for (size_t k = 0; k < count; k++) {
            const int first = 1 + 4 * static_cast<int>(k);
            at_pixel[k + 1] = b.createCompositeConstruct(v4, { float_at(first), float_at(first + 1), float_at(first + 2), float_at(first + 3) });
        }
    }

    const spv::Id reciprocal_w = b.createCompositeExtract(at_pixel[0], f32, 0);
    for (size_t k = 0; k < count; k++) {
        spv::Id divides = spv::NoResult;
        const spv::Id divided = create_vita_perspective_division(b, at_pixel[k + 1], reciprocal_w, corners.perspective_tables, divides);
        corners.interpolated.push_back({ at_pixel[k + 1], divided, b.createBinOp(spv::OpLogicalAnd, boolean, divides, perspective) });
    }
}

// The value of an input of the fragment shader at the pixel as a Vita interpolates it (see
// interpolate_at_vita_corners), or the one of the host cut like it for what has no corners
static spv::Id interpolate_like_vita(spv::Builder &b, const utils::SpirvUtilFunctions &utils, const TranslationState &translation_state, VitaCorners &corners, uint32_t location, spv::Id host_value) {
    const auto it = std::ranges::find(corners.locations, location);
    if (it == corners.locations.end())
        return to_vita_interpolation_precision(b, host_value);
    // the first input comes before any of the code of the program, which the others are in as well
    if (corners.interpolated.empty())
        interpolate_at_vita_corners(b, utils, translation_state, corners);
    const VitaCorners::Interpolated &interpolated = corners.interpolated[it - corners.locations.begin()];

    const spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
    const spv::Id boolean = b.makeBoolType();
    // a flat triangle, and one that is not divided as a Vita does, keep the value of the host
    const auto all4 = [&](spv::Id condition) {
        condition = b.createBinOp(spv::OpLogicalAnd, boolean, condition, corners.whole);
        return b.createCompositeConstruct(b.makeVectorType(boolean, 4), { condition, condition, condition, condition });
    };
    return b.createTriOp(spv::OpSelect, v4, all4(corners.same_w), interpolated.value, b.createTriOp(spv::OpSelect, v4, all4(interpolated.divides), interpolated.divided, to_vita_interpolation_precision(b, host_value)));
}

// Discards the fragment unless a Vita draws its pixel for the line the geometry shader gives (see VITA_LINE_LOCATION).
// A Vita snaps the ends to 16ths of a pixel and walks the line along its major axis. Each end belongs to the pixel
// whose diamond holds it (the open diamond, and its corners ahead on the major axis and back on the minor axis: the
// right and top corners for a line along x). The line starts at the pixel of its start, or at the next one when the
// start is outside any diamond and past the middle of its pixel, and stops before the pixel of its end, or at it when
// the end is outside any diamond and past its middle. An end inside a diamond and past its middle, or on its corner
// ahead on the major axis, is moved back half a pixel along the major axis and the half pixel step of the line along
// the minor axis, that step being about floor(8 * slope + 1/4) in 16ths from the slope a Vita keeps (see below). Each
// pixel along the major axis then draws the pixels of the minor axis whose centres are within half the width of the
// moved line at the centre of that pixel, those on one edge drawn: the edge above (or left of) the line, but the one
// below a line that goes down x major.
static void discard_outside_vita_line(spv::Builder &b, const utils::SpirvUtilFunctions &utils, TranslationState &translation_state) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id boolean = b.makeBoolType();
    const spv::Id v2 = b.makeVectorType(f32, 2);
    const spv::Id iv4 = b.makeVectorType(i32, 4);

    const spv::Id line_var = b.createVariable(spv::NoPrecision, spv::StorageClassInput, iv4, "vita_line");
    b.addDecoration(line_var, spv::DecorationLocation, VITA_LINE_LOCATION);
    b.addDecoration(line_var, spv::DecorationFlat);
    translation_state.interfaces.push_back(line_var);
    const spv::Id line = b.createLoad(line_var, spv::NoPrecision);

    const auto c = [&](int value) { return b.makeIntConstant(value); };
    const auto op = [&](spv::Op o, spv::Id type, spv::Id a, spv::Id v) { return b.createBinOp(o, type, a, v); };
    const auto add = [&](spv::Id a, spv::Id v) { return op(spv::OpIAdd, i32, a, v); };
    const auto sub = [&](spv::Id a, spv::Id v) { return op(spv::OpISub, i32, a, v); };
    const auto mul = [&](spv::Id a, spv::Id v) { return op(spv::OpIMul, i32, a, v); };
    const auto eq = [&](spv::Id a, spv::Id v) { return op(spv::OpIEqual, boolean, a, v); };
    const auto lt = [&](spv::Id a, spv::Id v) { return op(spv::OpSLessThan, boolean, a, v); };
    const auto ge = [&](spv::Id a, spv::Id v) { return op(spv::OpSGreaterThanEqual, boolean, a, v); };
    const auto gt = [&](spv::Id a, spv::Id v) { return op(spv::OpSGreaterThan, boolean, a, v); };
    const auto both = [&](spv::Id a, spv::Id v) { return op(spv::OpLogicalAnd, boolean, a, v); };
    const auto either = [&](spv::Id a, spv::Id v) { return op(spv::OpLogicalOr, boolean, a, v); };
    const auto no = [&](spv::Id a) { return b.createUnaryOp(spv::OpLogicalNot, boolean, a); };
    const auto pick = [&](spv::Id cond, spv::Id a, spv::Id v) { return b.createTriOp(spv::OpSelect, b.getTypeId(a), cond, a, v); };
    const auto iabs = [&](spv::Id a) { return b.createBuiltinCall(i32, utils.std_builtins, GLSLstd450SAbs, { a }); };
    const auto isign = [&](spv::Id a) { return b.createBuiltinCall(i32, utils.std_builtins, GLSLstd450SSign, { a }); };
    const auto shr = [&](spv::Id a, int bits) { return op(spv::OpShiftRightArithmetic, i32, a, c(bits)); };
    const auto at = [&](int index) { return b.createCompositeExtract(line, i32, index); };

    // the pixel, on the surface
    const spv::Id res_multiplier = b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_res_multiplier) }), spv::NoPrecision);
    const spv::Id frag_coord = b.createLoad(translation_state.frag_coord_id, spv::NoPrecision);
    spv::Id pixel = b.createOp(spv::OpVectorShuffle, v2, { { true, frag_coord }, { true, frag_coord }, { false, 0 }, { false, 1 } });
    pixel = b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450Floor, { b.createBinOp(spv::OpVectorTimesScalar, v2, pixel, op(spv::OpFDiv, f32, b.makeFloatConstant(1.0f), res_multiplier)) });
    const spv::Id px = b.createUnaryOp(spv::OpConvertFToS, i32, b.createCompositeExtract(pixel, f32, 0));
    const spv::Id py = b.createUnaryOp(spv::OpConvertFToS, i32, b.createCompositeExtract(pixel, f32, 1));

    const spv::Id sx[2] = { at(0), at(2) }, sy[2] = { at(1), at(3) };
    const spv::Id x_major = ge(iabs(sub(sx[1], sx[0])), iabs(sub(sy[1], sy[0])));
    spv::Id m[2], n[2];
    for (int i = 0; i < 2; i++) {
        m[i] = pick(x_major, sx[i], sy[i]);
        n[i] = pick(x_major, sy[i], sx[i]);
    }
    const spv::Id pm = pick(x_major, px, py), pn = pick(x_major, py, px);
    const spv::Id d = pick(gt(m[1], m[0]), c(1), c(-1));
    const spv::Id forward_dir = gt(d, c(0));

    // the pixel along the major axis each end belongs to, whether it is inside a diamond, past the middle of its pixel,
    // and whether it is on the corner of a diamond ahead on the major axis
    spv::Id pixel_of[2], inside[2], forward[2], corner[2];
    for (int i = 0; i < 2; i++) {
        const spv::Id fm = op(spv::OpBitwiseAnd, i32, m[i], c(15)), fn = op(spv::OpBitwiseAnd, i32, n[i], c(15));
        const spv::Id cm = shr(m[i], 4);
        const spv::Id ahead = both(eq(fm, c(0)), eq(fn, c(8)));
        const spv::Id side = both(eq(fm, c(8)), eq(fn, c(0)));
        const spv::Id diamond = lt(add(iabs(sub(fm, c(8))), iabs(sub(fn, c(8)))), c(8));
        inside[i] = either(ahead, either(side, diamond));
        const spv::Id owned = pick(ahead, sub(cm, c(1)), cm);
        const spv::Id unowned = pick(forward_dir, cm, sub(shr(add(m[i], c(15)), 4), c(1)));
        pixel_of[i] = pick(inside[i], owned, unowned);
        forward[i] = ge(mul(d, sub(m[i], add(mul(pixel_of[i], c(16)), c(8)))), c(0));
        corner[i] = ahead;
    }
    const spv::Id first = pick(either(inside[0], no(forward[0])), pixel_of[0], add(pixel_of[0], d));
    const spv::Id last = pick(either(inside[1], no(forward[1])), sub(pixel_of[1], d), pixel_of[1]);
    // the moved ends: half a pixel back along the major axis, and the half pixel step of the line along the minor axis
    const spv::Id dm0 = sub(m[1], m[0]), dn0 = sub(n[1], n[0]);
    // the half pixel step along the minor axis, in 16ths, from the slope as a Vita keeps it: the run and the rise cut to
    // 5 bits at the power of two of the run, the reciprocal of the run to 1/128, and the step floor(slope * 8 + 68/256)
    // for a line going down the minor axis or floor(slope * 8 + 58/256) for one going up
    const spv::Id run = iabs(dm0), rise = mul(dn0, d), size = iabs(rise);
    const spv::Id top_bit = b.createBuiltinCall(i32, utils.std_builtins, GLSLstd450FindUMsb, { run });
    const spv::Id long_run = ge(top_bit, c(4));
    const auto to_5_bits = [&](spv::Id v) {
        return pick(long_run, op(spv::OpShiftRightArithmetic, i32, v, sub(top_bit, c(4))), op(spv::OpShiftLeftLogical, i32, v, sub(c(4), top_bit)));
    };
    const spv::Id run_kept = to_5_bits(run), rise_kept = to_5_bits(size);
    const spv::Id divisor = pick(gt(run_kept, c(0)), run_kept, c(1));
    const spv::Id reciprocal = op(spv::OpSDiv, i32, add(c(2048), shr(divisor, 1)), divisor);
    const spv::Id slope_256 = mul(rise_kept, reciprocal);
    const spv::Id half_step = pick(gt(rise, c(0)), shr(add(slope_256, c(68)), 8), shr(sub(c(58), slope_256), 8));
    const spv::Id minor_move = mul(sub(c(0), d), half_step);
    spv::Id am[2], bn[2];
    for (int i = 0; i < 2; i++) {
        const spv::Id moved = both(inside[i], either(forward[i], corner[i]));
        am[i] = sub(m[i], pick(moved, mul(d, c(8)), c(0)));
        bn[i] = add(n[i], pick(moved, minor_move, c(0)));
    }

    spv::Id drawn = both(ge(mul(sub(pm, first), d), c(0)), ge(mul(sub(last, pm), d), c(0)));

    // the minor axis, exactly: the integers wrap, but they are exact when the result is small, and the floats tell
    // the sign when it is not
    const spv::Id dm = sub(am[1], am[0]), dn = sub(bn[1], bn[0]);
    const spv::Id s = isign(dm);
    const spv::Id top_in = no(both(x_major, gt(mul(isign(dn), s), c(0))));
    const spv::Id width = b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_line_width) }), spv::NoPrecision);
    const spv::Id half_width = b.createUnaryOp(spv::OpConvertFToS, i32, b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450Round, { op(spv::OpFMul, f32, width, b.makeFloatConstant(8.0f)) }));
    const spv::Id centre_m = add(mul(pm, c(16)), c(8)), centre_n = add(mul(pn, c(16)), c(8));
    const spv::Id a = sub(centre_n, bn[0]), e = sub(centre_m, am[0]);
    const spv::Id v_int = mul(sub(mul(a, dm), mul(dn, e)), s);
    const spv::Id h_int = mul(half_width, iabs(dm));
    const auto to_f = [&](spv::Id v) { return b.createUnaryOp(spv::OpConvertSToF, f32, v); };
    const spv::Id v_float = op(spv::OpFMul, f32, op(spv::OpFSub, f32, op(spv::OpFMul, f32, to_f(a), to_f(dm)), op(spv::OpFMul, f32, to_f(dn), to_f(e))), to_f(s));
    const spv::Id h_float = op(spv::OpFMul, f32, to_f(half_width), to_f(iabs(dm)));
    const auto sign_of = [&](spv::Id exact, spv::Id estimate) {
        const spv::Id small = op(spv::OpFOrdLessThan, boolean, b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FAbs, { estimate }), b.makeFloatConstant(1073741824.0f));
        return pick(small, isign(exact), b.createUnaryOp(spv::OpConvertFToS, i32, b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FSign, { estimate })));
    };
    const spv::Id low = sign_of(add(v_int, h_int), op(spv::OpFAdd, f32, v_float, h_float));
    const spv::Id high = sign_of(sub(v_int, h_int), op(spv::OpFSub, f32, v_float, h_float));
    drawn = both(drawn, either(gt(low, c(0)), both(eq(low, c(0)), top_in)));
    drawn = both(drawn, either(lt(high, c(0)), both(eq(high, c(0)), no(top_in))));
    drawn = both(drawn, no(eq(dm, c(0))));
    // a line too far for these integers is drawn whole
    drawn = either(drawn, eq(at(0), c(std::numeric_limits<int32_t>::min())));

    spv::Builder::If outside(no(drawn), spv::SelectionControlMaskNone, b);
    b.makeStatementTerminator(spv::OpKill, "discard");
    outside.makeEndIf();
}

static void create_fragment_inputs(spv::Builder &b, SpirvShaderParameters &parameters, utils::SpirvUtilFunctions &utils, const FeatureState &features, TranslationState &translation_state, NonDependentTextureQueryCallInfos &tex_query_infos, SamplerMap &samplers,
    const SceGxmProgram &program) {
    static const std::unordered_map<std::uint32_t, std::pair<std::string, std::uint32_t>> name_map = {
        { 0xD000, { "v_Position", 0 } },
        { 0xC000, { "v_Fog", 3 } },
        { 0xA000, { "v_Color0", 1 } },
        { 0xB000, { "v_Color1", 2 } },
        { 0x0, { "v_TexCoord0", 4 } },
        { 0x1000, { "v_TexCoord1", 5 } },
        { 0x2000, { "v_TexCoord2", 6 } },
        { 0x3000, { "v_TexCoord3", 7 } },
        { 0x4000, { "v_TexCoord4", 8 } },
        { 0x5000, { "v_TexCoord5", 9 } },
        { 0x6000, { "v_TexCoord6", 10 } },
        { 0x7000, { "v_TexCoord7", 11 } },
        { 0x8000, { "v_TexCoord8", 12 } },
        { 0x9000, { "v_TexCoord9", 13 } },
    };

    // Both vertex output and this struct should stay in a larger varying struct
    auto vertex_varyings_ptr = program.vertex_varyings();

    auto descriptor = vertex_varyings_ptr->frag_attribute_descriptor();

    std::uint32_t pa_offset = 0;
    std::uint32_t anon_tex_count = 0;

    const SceGxmProgramParameter *const gxp_parameters = program.program_parameters();

    // Store the coords
    std::array<shader::usse::Coord, 11> coords;

    spv::Id f32 = b.makeFloatType(32);
    spv::Id v4 = b.makeVectorType(f32, 4);

    spv::Id current_coord = b.createVariable(spv::NoPrecision, spv::StorageClassInput, v4, "gl_FragCoord");
    b.addDecoration(current_coord, spv::DecorationBuiltIn, spv::BuiltInFragCoord);

    translation_state.interfaces.push_back(current_coord);
    translation_state.frag_coord_id = current_coord;

    if (features.emulate_vita_precision && translation_state.hints->vita_lines) {
        // a line is drawn as a quad, which may face either way, and a line faces the front: also for the program, which
        // can read the facing
        translation_state.front_facing_id = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, b.makeBoolType(), "line_front_facing", b.makeBoolConstant(true));
    } else {
        const spv::Id front_facing = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeBoolType(), "gl_FrontFacing");
        b.addDecoration(front_facing, spv::DecorationBuiltIn, spv::BuiltInFrontFacing);
        translation_state.interfaces.push_back(front_facing);
        translation_state.front_facing_id = front_facing;
    }

    if (features.emulate_vita_precision && translation_state.hints->vita_lines)
        discard_outside_vita_line(b, utils, translation_state);

    if (features.emulate_vita_depth && translation_state.hints->vita_depth) {
        const spv::Id iv4 = b.makeVectorType(b.makeIntType(32), 4);
        for (uint32_t i = 0; i < 3; i++) {
            const spv::Id var = b.createVariable(spv::NoPrecision, spv::StorageClassInput, iv4, fmt::format("vita_depth{}", i).c_str());
            b.addDecoration(var, spv::DecorationLocation, VITA_DEPTH_LOCATIONS[i]);
            b.addDecoration(var, spv::DecorationFlat);
            translation_state.interfaces.push_back(var);
            translation_state.vita_depth_ids[i] = var;
        }
    }

    VitaCorners corners;
    // the corners of a triangle, or of the one a Vita interpolates along a line (see VITA_LINE_CORNERS_BASE_LOCATION)
    const bool line_corners = translation_state.hints->vita_lines && features.support_vita_iterators;
    if (features.emulate_vita_precision && (translation_state.hints->vita_iterators || line_corners)) {
        const uint32_t base_location = translation_state.hints->vita_iterators ? VITA_CORNERS_BASE_LOCATION : VITA_LINE_CORNERS_BASE_LOCATION;
        corners.locations = get_vita_iterator_locations(program);
        corners.exact = features.emulate_vita_depth;
        const auto flat_input = [&](uint32_t location, const std::string &name) {
            const spv::Id var = b.createVariable(spv::NoPrecision, spv::StorageClassInput, v4, name.c_str());
            b.addDecoration(var, spv::DecorationLocation, location);
            b.addDecoration(var, spv::DecorationFlat);
            translation_state.interfaces.push_back(var);
            return var;
        };
        const uint32_t count = static_cast<uint32_t>(corners.locations.size());
        for (uint32_t k = 0; k < count; k++) {
            std::array<spv::Id, 3> values;
            for (uint32_t i = 0; i < 3; i++)
                values[i] = flat_input(base_location + 3 * k + i, fmt::format("vita_value{}_{}", k, i));
            corners.values.push_back(values);
        }
        if (count > 0)
            for (uint32_t i = 0; i < 3; i++)
                corners.positions[i] = flat_input(base_location + 3 * count + i, fmt::format("vita_corner{}", i));
    }

    // It may actually be total fragments input
    for (size_t i = 0; i < vertex_varyings_ptr->varyings_count; i++, descriptor++) {
        // 4 bit flag indicates a PA!
        if ((descriptor->attribute_info & 0x4000F000) != 0xF000) {
            std::uint32_t input_id = (descriptor->attribute_info & 0x4000F000);

            std::string pa_name;
            std::uint32_t pa_loc = 0;

            if (input_id & 0x40000000) {
                pa_name = "v_SpriteCoord";
            } else {
                pa_name = name_map.at(input_id).first;
                pa_loc = name_map.at(input_id).second;
            }

            std::string_view pa_type = "uchar";
            DataType pa_dtype = DataType::UINT8;

            uint32_t input_type = (descriptor->attribute_info & 0x30100000);

            if (input_type == 0x20000000) {
                pa_type = "half";
                pa_dtype = DataType::F16;
            } else if (input_type == 0x10000000) {
                pa_type = "fixed";
                pa_dtype = DataType::C10;
            } else if (input_type == 0x100000) {
                if (input_id == 0xA000 || input_id == 0xB000) {
                    pa_type = "float";
                    pa_dtype = DataType::F32;
                }
            } else if (input_id != 0xA000 && input_id != 0xB000) {
                pa_type = "float";
                pa_dtype = DataType::F32;
            }

            // Create PA Iterator SPIR-V variable
            const auto num_comp = ((descriptor->attribute_info >> 22) & 3) + 1;

            // Force this to 4. TODO: Don't
            // Reason is for compatibility between vertex and fragment. This is like an anti-crash when linking.
            // Fragment will only copy what it needed.
            const auto pa_iter_type = b.makeVectorType(b.makeFloatType(32), 4);
            const auto pa_iter_size = num_comp;
            spv::Id pa_iter_var = spv::NoResult;

            // TODO how about centroid?
            if (input_id == 0xD000) {
                pa_iter_var = b.createLoad(translation_state.frag_coord_id, spv::NoPrecision);
                if (translation_state.window_depth_id != spv::NoResult) {
                    const auto window_depth = b.createLoad(translation_state.window_depth_id, spv::NoPrecision);
                    const auto depth = b.createCompositeExtract(window_depth, f32, 0);
                    const auto flag = b.createCompositeExtract(window_depth, f32, 1);
                    const auto active = b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), flag, b.makeFloatConstant(0.5f));
                    const auto ordinary_depth = b.createCompositeExtract(pa_iter_var, f32, 2);
                    const auto restored_depth = b.createTriOp(spv::OpSelect, f32, active, depth, ordinary_depth);
                    pa_iter_var = b.createOp(spv::OpCompositeInsert, v4, { restored_depth, pa_iter_var, 2 });
                }

                // divide by the resolution multiplier
                spv::Id res_multiplier = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_res_multiplier) });
                res_multiplier = b.createLoad(res_multiplier, spv::NoPrecision);
                // don't change the z and w coords
                spv::Id one = b.makeFloatConstant(1.0f);
                res_multiplier = b.createCompositeConstruct(v4, { res_multiplier, res_multiplier, one, one });

                pa_iter_var = b.createBinOp(spv::OpFDiv, v4, pa_iter_var, res_multiplier);
            } else {
                spv::Decoration precision = get_data_type_size(pa_dtype) < 4 ? spv::DecorationRelaxedPrecision : spv::NoPrecision;
                pa_iter_var = b.createVariable(precision, spv::StorageClassInput, pa_iter_type, pa_name.c_str());
                b.addDecoration(pa_iter_var, spv::DecorationLocation, pa_loc);

                translation_state.interfaces.push_back(pa_iter_var);

                if (features.emulate_vita_precision)
                    pa_iter_var = interpolate_like_vita(b, utils, translation_state, corners, pa_loc, b.createLoad(pa_iter_var, spv::NoPrecision));
            }

            translation_state.var_to_regs.push_back(
                { pa_iter_var,
                    true,
                    pa_offset,
                    pa_iter_size,
                    pa_dtype,
                    false });
            LOG_DEBUG("Iterator: pa{} = ({}{}) {}", pa_offset, pa_type, num_comp, pa_name);

            bool do_coord = false;

            if (input_id <= 0x9000) {
                input_id /= 0x1000;
                do_coord = true;
            } else if (input_id == 0xD000) {
                // Not sure, comment out for now
                // input_id = 10;
                // do_coord = true;
            }

            if (do_coord) {
                coords[input_id].first = pa_iter_var;
                coords[input_id].second = static_cast<int>(DataType::F32);
            }

            pa_offset += ((descriptor->size >> 4) & 3) + 1;
        }

        uint32_t tex_coord_index = (descriptor->attribute_info & 0x40F);

        // Process texture query variable (iterator), stored on a PA (primary attribute) register
        if (tex_coord_index != 0xF) {
            if (tex_coord_index == 0x400) {
                // Texcoord variable
                tex_coord_index = 10;
            }

            std::string tex_name = "";
            std::string_view sampling_type = "2D";
            spv::Dim dim_type = spv::Dim2D;
            const uint32_t sampler_resource_index = descriptor->resource_index;

            bool anonymous = false;

            for (std::uint32_t p = 0; p < program.parameter_count; p++) {
                const SceGxmProgramParameter &parameter = gxp_parameters[p];

                if (parameter.resource_index == sampler_resource_index && parameter.category == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
                    tex_name = gxp::parameter_name(parameter);

                    if (parameter.is_sampler_cube()) {
                        dim_type = spv::DimCube;
                        sampling_type = "CUBE";
                    }

                    break;
                }
            }

            if (tex_name.empty()) {
                // log only once
                LOG_INFO_ONCE("Sample symbol stripped, using anonymous name");

                anonymous = true;
                tex_name = fmt::format("anonymousTexture{}", anon_tex_count++);
            }

            const auto component_type = (descriptor->component_info >> 4) & 3;
            const auto swizzle_texcoord = (descriptor->attribute_info & 0x300);

            std::string_view component_type_str = "????";
            DataType store_type = DataType::F16;
            switch (component_type) {
            // 0 should be integral
            case 0: {
                component_type_str = "intX";
                store_type = DataType::UNK;
                break;
            }
            case 1: {
                // Maybe char?
                LOG_WARN("Unsupported texture component: {}", component_type);
                break;
            }
            case 2: {
                component_type_str = "half";
                store_type = DataType::F16;
                break;
            }
            case 3: {
                component_type_str = "float";
                store_type = DataType::F32;
                break;
            }
            default: {
                LOG_WARN("Unsupported texture component: {}", component_type);
                break;
            }
            }

            std::string_view swizzle_str = ".xy";
            std::string_view projecting;

            if (swizzle_texcoord != 0x100) {
                projecting = "proj";
            }

            int prod_pos = -1;

            if (swizzle_texcoord == 0x300) {
                swizzle_str = ".xyz";
                prod_pos = 2;
            } else if (swizzle_texcoord == 0x200) {
                swizzle_str = ".xyw";

                // Not really sure
                prod_pos = 3;
            }

            // Cube has no projection. 3 components are just for normal sampling
            if (dim_type == spv::DimCube) {
                prod_pos = -1;
            }

            std::string_view centroid_str;

            if ((descriptor->attribute_info & 0x10) == 0x10) {
                centroid_str = "_CENTROID";
            }

            uint32_t num_component = 4;

            if ((descriptor->component_info & 0x40) != 0x40) {
                num_component = 4;
            } /* else number of components = texture pixel component count. Too bad its not yet supported */

            std::string texcoord_name = (tex_coord_index == 10) ? "POINTCOORD" : ("TEXCOORD" + std::to_string(tex_coord_index));
            LOG_TRACE("pa{} = tex{}{}<{}{}>({}, {}{}{})", pa_offset, sampling_type, projecting,
                component_type_str, num_component, tex_name, texcoord_name, centroid_str, swizzle_str);

            std::string tex_query_var_name = "tex_query";
            tex_query_var_name += std::to_string(tex_coord_index);

            NonDependentTextureQueryCallInfo tex_query_info;
            tex_query_info.store_type = static_cast<int>(store_type);
            tex_query_info.dim = (dim_type == spv::Dim2D) ? 2 : 3;

            const SceGxmTextureFormat texture_format = translation_state.is_fragment ? translation_state.hints->fragment_textures[sampler_resource_index] : translation_state.hints->vertex_textures[sampler_resource_index];
            tex_query_info.component_type = get_texture_component_type(texture_format);
            tex_query_info.component_count = get_texture_component_count(texture_format);

            // Size of this extra pa occupied
            // Force this to be PRIVATE
            const auto size = ((descriptor->size >> 6) & 3) + 1;
            tex_query_info.dest_offset = pa_offset;

            tex_query_info.coord_index = tex_coord_index;
            tex_query_info.prod_pos = prod_pos;
            tex_query_info.sampler_index = sampler_resource_index;

            if (anonymous && !samplers.contains(sampler_resource_index)) {
                // Probably not gonna be used in future, just for non-dependent queries
                tex_query_info.sampler = create_param_sampler(b, (program.is_vertex() ? "vertTex_" : "fragTex_") + tex_name, dim_type);

                b.addDecoration(tex_query_info.sampler, spv::DecorationBinding, sampler_resource_index);
                if (translation_state.is_vulkan)
                    b.addDecoration(tex_query_info.sampler, spv::DecorationDescriptorSet, program.is_vertex() ? 2 : 3);
                samplers[sampler_resource_index] = { tex_query_info.sampler, sampler_resource_index, tex_query_info.component_type, tex_query_info.component_count, (dim_type == spv::DimCube) };
            } else {
                tex_query_info.sampler = samplers[sampler_resource_index].id;
            }

            if (store_type == DataType::F16)
                b.setPrecision(tex_query_info.sampler, spv::DecorationRelaxedPrecision);
            tex_query_infos.push_back(tex_query_info);

            pa_offset += size;
        }
    }

    static constexpr std::uint32_t TEXCOORD_BASE_LOCATION = 4;

    for (auto &query_info : tex_query_infos) {
        if (coords[query_info.coord_index].first == spv::NoResult) {
            // Create an 'in' variable
            // TODO: this really right?
            std::string coord_name = "v_TexCoord";

            if (query_info.coord_index == 10) {
                coord_name = "gl_PointCoord";
            } else {
                coord_name += std::to_string(query_info.coord_index);
            }

            coords[query_info.coord_index].first = b.createVariable(spv::NoPrecision, spv::StorageClassInput,
                b.makeVectorType(b.makeFloatType(32), /*tex_coord_comp_count*/ query_info.coord_index == 10 ? 2 : 4), coord_name.c_str());

            if (query_info.coord_index == 10)
                b.addDecoration(coords[query_info.coord_index].first, spv::DecorationBuiltIn, spv::BuiltInPointCoord);
            else
                b.addDecoration(coords[query_info.coord_index].first, spv::DecorationLocation, TEXCOORD_BASE_LOCATION + query_info.coord_index);

            translation_state.interfaces.push_back(coords[query_info.coord_index].first);
            if (features.emulate_vita_precision && query_info.coord_index != 10)
                coords[query_info.coord_index].first = interpolate_like_vita(b, utils, translation_state, corners, TEXCOORD_BASE_LOCATION + query_info.coord_index, b.createLoad(coords[query_info.coord_index].first, spv::NoPrecision));

            coords[query_info.coord_index].second = static_cast<int>(DataType::F32);
        }

        query_info.coord = coords[query_info.coord_index];
    }

    if (features.use_mask_bit) {
        if (!translation_state.is_vulkan && !translation_state.is_target_glsl) {
            // AMD reads zeros from storage images in OpenGL SPIR-V shaders, which discarded every fragment
            const spv::Id mask = create_param_sampler(b, "f_mask", spv::Dim2D);
            b.addDecoration(mask, spv::DecorationBinding, MASK_TEXTURE_SLOT_SAMPLER);
            translation_state.mask_id = mask;
            translation_state.mask_is_sampled = true;
        } else {
            const spv::Id mask = create_builtin_sampler(b, features, translation_state, "f_mask");
            translation_state.mask_id = mask;

            if (translation_state.is_vulkan) {
                b.addDecoration(mask, spv::DecorationBinding, 1);
                b.addDecoration(mask, spv::DecorationDescriptorSet, 1);
            } else {
                b.addDecoration(mask, spv::DecorationBinding, MASK_TEXTURE_SLOT_IMAGE);
            }
        }
    }

    if (translation_state.is_vulkan && !translation_state.is_maskupdate) {
        if (features.use_mask_bit && (translation_state.hints->mask_test || translation_state.hints->masked_framebuffer_fetch))
            discard_masked_fragments(b, translation_state);

        if (reads_frag_color(program, *translation_state.hints) && features.should_use_shader_interlock())
            b.createNoResultOp(spv::OpBeginInvocationInterlockEXT);
    }

    if (reads_frag_color(program, *translation_state.hints)) {
        // There might be a chance that this shader also reads from OUTPUT bank. We will load last state frag data
        spv::Id source = spv::NoResult;

        Operand target_to_store;

        target_to_store.bank = RegisterBank::OUTPUT;
        target_to_store.num = 0;
        target_to_store.type = std::get<0>(shader::get_parameter_type_store_and_name(program.get_fragment_output_type()));

        // see frag_finalize for the following cases
        if (target_to_store.type == DataType::INT32 || target_to_store.type == DataType::UINT32)
            target_to_store.type = (gxm::get_base_format(translation_state.hints->color_format) == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16) ? DataType::F16 : DataType::F32;

        if (gxm::get_base_format(translation_state.hints->color_format) == SCE_GXM_COLOR_BASE_FORMAT_F32F32 && vertex_varyings_ptr->output_comp_count > 2) {
            if (target_to_store.type == DataType::F16)
                target_to_store.type = DataType::F32;
        }

        spv::Decoration precision = get_data_type_size(target_to_store.type) < 4 ? spv::DecorationRelaxedPrecision : spv::NoPrecision;
        if (target_to_store.type == DataType::INT16 || target_to_store.type == DataType::UINT16)
            // a F16 cannot hold a INT16 or UINT16
            precision = spv::NoPrecision;

        if (translation_state.hints->shader_blend != 0)
            translation_state.blend_dst_id = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, v4, "blend_dst");

        auto store_source_result = [&](const bool direct_store = false) {
            if (source != spv::NoResult) {
                // the raw values of the surface are only read back by the program
                if (translation_state.blend_dst_id != spv::NoResult && !direct_store)
                    b.createStore(source, translation_state.blend_dst_id);
                if (!program.is_frag_color_used())
                    return;

                if (!direct_store && !is_float_data_type(target_to_store.type)) {
                    source = utils::convert_to_int(b, utils, source, target_to_store.type, true);
                }

                utils::store(b, parameters, utils, features, target_to_store, source, 0b1111, 0);
            }
        };

        if (features.direct_fragcolor && (translation_state.is_vulkan || translation_state.is_target_glsl)) {
            // The GPU supports gl_LastFragData.
            // On Vulkan this is a subpass input, it is similar to gl_LastFragData (and should have the same speed on integrated GPUs)
            // This is not supported on OpenGL with SpirV
            const spv::Id image_type = b.makeImageType(f32, spv::DimSubpassData, false, false, false, 2, spv::ImageFormatUnknown);
            const spv::Id last_frag_data = b.createVariable(precision, spv::StorageClassUniformConstant, image_type, "last_frag_data");
            b.addDecoration(last_frag_data, spv::DecorationInputAttachmentIndex, 0);
            if (translation_state.is_vulkan) {
                b.addDecoration(last_frag_data, spv::DecorationBinding, translation_state.hints->masked_framebuffer_fetch ? 2 : 0);
                b.addDecoration(last_frag_data, spv::DecorationDescriptorSet, 1);
            }

            // we must read from the image at coordinates (0,0) (offset from the current pixel) to get the last pixel value
            spv::Id coord_0 = b.makeIntConstant(0);
            const spv::Id ivec2 = b.makeVectorType(b.makeIntType(32), 2);
            coord_0 = b.makeCompositeConstant(ivec2, { coord_0, coord_0 });
            source = b.createOp(spv::OpImageRead, v4, { b.createLoad(last_frag_data, spv::NoPrecision), coord_0 });
            b.setPrecision(source, precision);

            translation_state.last_frag_data_id = last_frag_data;
        } else if (features.support_shader_interlock || features.support_texture_barrier) {
            // Create a global sampler, which is our color attachment
            spv::Id color_attachment = create_builtin_sampler(b, features, translation_state, "f_colorAttachment");
            b.addDecoration(color_attachment, spv::DecorationCoherent);
            b.setPrecision(color_attachment, precision);
            spv::Id color_attachment_raw = spv::NoResult;

            if (translation_state.is_vulkan) {
                b.addDecoration(color_attachment, spv::DecorationBinding, 0);
                b.addDecoration(color_attachment, spv::DecorationDescriptorSet, 1);
            } else {
                b.addDecoration(color_attachment, spv::DecorationBinding, COLOR_ATTACHMENT_TEXTURE_SLOT_IMAGE);
            }
            translation_state.color_attachment_id = color_attachment;

            spv::Id i32 = b.makeIntegerType(32, true);
            current_coord = b.createUnaryOp(spv::OpConvertFToS, b.makeVectorType(i32, 4), b.createLoad(current_coord, spv::NoPrecision));
            current_coord = b.createOp(spv::OpVectorShuffle, b.makeVectorType(i32, 2), { { true, current_coord }, { true, current_coord }, { false, 0 }, { false, 1 } });

            auto store_normal_with_srgb = [&]() {
                b.setPrecision(source, precision);
                const spv::Id old_source = source;
                spv::Builder::If srgb_cond(get_is_srgb(b, parameters, translation_state), spv::SelectionControlMaskNone, b);

                const spv::Id v3 = b.makeVectorType(f32, 3);
                spv::Id rgb = b.createOp(spv::OpVectorShuffle, v3, { { true, source }, { true, source }, { false, 0 }, { false, 1 }, { false, 2 } });
                rgb = srgb_to_linear(b, utils.std_builtins, rgb);
                b.setPrecision(rgb, precision);
                source = b.createOp(spv::OpVectorShuffle, v4, { { true, rgb }, { true, source }, { false, 0 }, { false, 1 }, { false, 2 }, { false, 6 } });

                store_source_result();

                srgb_cond.makeBeginElse();
                source = old_source;
                store_source_result();
                srgb_cond.makeEndIf();
            };

            if (features.preserve_f16_nan_as_u16) {
                spv::Id uiv4 = b.makeVectorType(b.makeUintType(32), 4);

                color_attachment_raw = create_builtin_sampler_for_raw(b, features, translation_state, "f_colorAttachment_rawUI");
                if (translation_state.is_vulkan) {
                    b.addDecoration(color_attachment_raw, spv::DecorationBinding, 2);
                    b.addDecoration(color_attachment_raw, spv::DecorationDescriptorSet, 1);
                } else {
                    b.addDecoration(color_attachment_raw, spv::DecorationBinding, COLOR_ATTACHMENT_RAW_TEXTURE_SLOT_IMAGE);
                }
                translation_state.color_attachment_raw_id = color_attachment_raw;

                const spv::Id use_raw_image = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_use_raw_image) });
                spv::Id load_normal_cond = b.createBinOp(spv::OpFOrdLessThan, b.makeBoolType(), b.createLoad(use_raw_image, spv::NoPrecision), b.makeFloatConstant(0.5f));
                spv::Builder::If cond_builder(load_normal_cond, spv::SelectionControlMaskNone, b);

                source = b.createOp(spv::OpImageRead, v4, { b.createLoad(color_attachment, spv::NoPrecision), current_coord });
                store_normal_with_srgb();
                cond_builder.makeBeginElse();
                color_attachment = color_attachment_raw;
                source = b.createOp(spv::OpImageRead, uiv4, { b.createLoad(color_attachment, spv::NoPrecision), current_coord });
                // the halves of the raw read, as floats
                const auto decode_raw_halves = [&]() {
                    const spv::Id u32 = b.makeUintType(32);
                    const spv::Id v2 = b.makeVectorType(f32, 2);
                    const spv::Id mask = b.makeUintConstant(0xFFFFu);
                    const spv::Id shift = b.makeUintConstant(16u);
                    const spv::Id c0 = b.createBinOp(spv::OpBitwiseAnd, u32, b.createCompositeExtract(source, u32, 0), mask);
                    const spv::Id c1 = b.createBinOp(spv::OpShiftLeftLogical, u32, b.createCompositeExtract(source, u32, 1), shift);
                    const spv::Id c2 = b.createBinOp(spv::OpBitwiseAnd, u32, b.createCompositeExtract(source, u32, 2), mask);
                    const spv::Id c3 = b.createBinOp(spv::OpShiftLeftLogical, u32, b.createCompositeExtract(source, u32, 3), shift);
                    const spv::Id p0 = b.createBinOp(spv::OpBitwiseOr, u32, c0, c1);
                    const spv::Id p1 = b.createBinOp(spv::OpBitwiseOr, u32, c2, c3);
                    const spv::Id xy = b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450UnpackHalf2x16, { p0 });
                    const spv::Id zw = b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450UnpackHalf2x16, { p1 });
                    return b.createOp(spv::OpVectorShuffle, v4, { { true, xy }, { true, zw }, { false, 0 }, { false, 1 }, { false, 2 }, { false, 3 } });
                };
                if (target_to_store.type == DataType::F16) {
                    // the shader that blends needs the destination as numbers, besides the bits the program reads
                    if (translation_state.blend_dst_id != spv::NoResult)
                        b.createStore(decode_raw_halves(), translation_state.blend_dst_id);
                    target_to_store.type = DataType::UINT16;
                    store_source_result(true);
                } else {
                    source = decode_raw_halves();
                    store_source_result();
                }
                cond_builder.makeEndIf();

                source = spv::NoResult;
            } else {
                source = b.createOp(spv::OpImageRead, v4, { b.createLoad(color_attachment, spv::NoPrecision), current_coord });
                store_normal_with_srgb();
                source = 0;
            }
        } else {
            // Try to initialize outs[0] to some nice value. In case the GPU has garbage data for our shader
            spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
            spv::Id rezero = b.makeFloatConstant(0.0f);
            source = b.makeCompositeConstant(v4, { rezero, rezero, rezero, rezero });
        }

        store_source_result();
    }
}

// For uniform buffer resigned in registers
static void copy_uniform_block_to_register(spv::Builder &builder, spv::Id sa_bank, spv::Id block, const int start, const int vec4_count, const int block_vec4_count) {
    int start_in_vec4_granularity = start / 4;

    // Unrolled, so that the registers are only indexed by constants: a register bank indexed by a variable
    // is kept in memory by some drivers (Adreno OpenGL ES), which makes every access to it slow.
    // A constant index past the bank, or past the block (whose size comes from the uniforms declared in it,
    // which can end before the registers of its container), does not compile, so what is past either is left out.
    constexpr int sa_vec4_count = REG_SA_COUNT / 4;
    const int copy_count = std::min(vec4_count, block_vec4_count);
    for (int i = 0; i < copy_count && i + start_in_vec4_granularity < sa_vec4_count; i++) {
        spv::Id to_copy = utils::create_access_chain(builder, builder.getStorageClass(block), block, { builder.makeIntConstant(i) });
        to_copy = builder.createLoad(to_copy, spv::NoPrecision);
        spv::Id dest = utils::create_access_chain(builder, spv::StorageClassPrivate, sa_bank, { builder.makeIntConstant(i + start_in_vec4_granularity) });
        spv::Id dest_friend = spv::NoResult;

        if (start % 4 == 0) {
            builder.createStore(to_copy, dest);
        } else {
            const bool has_friend = i + start_in_vec4_granularity + 1 < sa_vec4_count;
            dest_friend = has_friend ? utils::create_access_chain(builder, spv::StorageClassPrivate, sa_bank, { builder.makeIntConstant(i + start_in_vec4_granularity + 1) }) : spv::NoResult;

            std::vector<spv::IdImmediate> ops_copy_1 = { { true, builder.createLoad(dest, spv::NoPrecision) }, { true, to_copy } };
            std::vector<spv::IdImmediate> ops_copy_2 = { { true, has_friend ? builder.createLoad(dest_friend, spv::NoPrecision) : to_copy }, { true, to_copy } };

            for (int i = 0; i < start % 4; i++) {
                ops_copy_1.push_back({ false, (unsigned)i });
                ops_copy_2.push_back({ false, (unsigned)(4 + (4 - start % 4) + i) });
            }

            for (int i = 0; i < (4 - start % 4); i++) {
                ops_copy_1.push_back({ false, (unsigned)(4 + i) });
                ops_copy_2.push_back({ false, (unsigned)((start % 4) + i) });
            }

            to_copy = builder.createOp(spv::OpVectorShuffle, builder.getTypeId(to_copy), ops_copy_1);
            spv::Id to_copy_2 = builder.createOp(spv::OpVectorShuffle, builder.getTypeId(to_copy), ops_copy_2);

            builder.createStore(to_copy, dest);
            if (has_friend)
                builder.createStore(to_copy_2, dest_friend);
        }
    }
}

static SpirvShaderParameters create_parameters(spv::Builder &b, const SceGxmProgram &program, utils::SpirvUtilFunctions &utils,
    const FeatureState &features, TranslationState &translation_state, SceGxmProgramType program_type, NonDependentTextureQueryCallInfos &texture_queries) {
    SpirvShaderParameters spv_params = {};
    const SceGxmProgramParameter *const gxp_parameters = program.program_parameters();

    // Make array type. TODO: Make length configurable
    spv::Id f32_type = b.makeFloatType(32);
    spv::Id i32_type = b.makeIntType(32);
    spv::Id b_type = b.makeBoolType();

    spv::Id f32_v4_type = b.makeVectorType(f32_type, 4);
    spv::Id pa_arr_type = b.makeArrayType(f32_v4_type, b.makeIntConstant(REG_PA_COUNT / 4), 0);
    spv::Id sa_arr_type = b.makeArrayType(f32_v4_type, b.makeIntConstant(REG_SA_COUNT / 4), 0);
    spv::Id i_arr_type = b.makeArrayType(f32_v4_type, b.makeIntConstant(REG_I_COUNT / 4), 0);
    spv::Id temp_arr_type = b.makeArrayType(f32_v4_type, b.makeIntConstant(REG_TEMP_COUNT / 4), 0);
    spv::Id index_arr_type = b.makeArrayType(i32_type, b.makeIntConstant(REG_INDEX_COUNT / 4), 0);
    spv::Id pred_arr_type = b.makeArrayType(b_type, b.makeIntConstant(REG_PRED_COUNT / 4), 0);
    spv::Id o_arr_type = b.makeArrayType(f32_v4_type, b.makeIntConstant(REG_O_COUNT / 4), 0);

    // Create register banks
    // programs may read a register before writing it, which some GPUs (RDNA4) give garbage for: they all start at zero
    const auto create_bank = [&b](spv::Id type, const char *name) {
        return b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, type, name, b.makeNullConstant(type));
    };
    spv_params.ins = create_bank(pa_arr_type, "pa");
    spv_params.uniforms = create_bank(sa_arr_type, "sa");
    spv_params.internals = create_bank(i_arr_type, "internals");
    spv_params.temps = create_bank(temp_arr_type, "r");
    spv_params.predicates = create_bank(pred_arr_type, "p");
    spv_params.indexes = create_bank(index_arr_type, "idx");
    spv_params.outs = create_bank(o_arr_type, "outs");

    SamplerMap samplers;

    using literal_pair = std::pair<std::uint32_t, spv::Id>;

    std::vector<literal_pair> literal_pairs;

    const auto program_input = shader::get_program_input(program);

    std::map<int, int> buffer_bases;
    std::map<int, std::uint32_t> buffer_sizes;

    auto convert_buffer_idx_to_host = [](int idx) {
        if (idx < SCE_GXM_MAX_UNIFORM_BUFFERS)
            return idx + SCE_GXM_UNIFORM_BUFFER_OFFSET;
        return SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
    };

    for (const auto &buffer : program_input.uniform_buffers) {
        if (buffer.index >= SCE_GXM_REAL_MAX_UNIFORM_BUFFER)
            continue;

        const auto buffer_size = (buffer.size + 3) / 4;
        buffer_sizes.emplace(convert_buffer_idx_to_host(buffer.index), buffer_size);
    }

    const uint16_t buffer_count = buffer_sizes.empty() ? 0 : (buffer_sizes.rbegin()->first + 1);
    const uint16_t texture_count = std::bit_width(gxp::get_textures_used(program).to_ulong());

    int last_base = 0;
    int total_members = 0;

    if (!features.enable_memory_mapping && !buffer_sizes.empty()) {
        std::vector<spv::Id> buffer_container_member_types;
        const bool is_vert = (program_type == SceGxmProgramType::Vertex);

        for (auto &[buffer_index, buffer_size] : buffer_sizes) {
            SpirvUniformBufferInfo buffer_info;
            buffer_info.base = last_base;
            buffer_info.size = buffer_size * 16;
            buffer_info.index_in_container = total_members++;

            buffer_bases.emplace(buffer_index, last_base);
            spv_params.buffers.emplace(buffer_index, buffer_info);

            last_base += buffer_size * 16;

            spv::Id buffer_type_arr = b.makeArrayType(f32_v4_type, b.makeIntConstant(buffer_size), 16);
            b.addDecoration(buffer_type_arr, spv::DecorationArrayStride, 16);

            buffer_container_member_types.push_back(buffer_type_arr);
        }

        spv::Id buffer_container_type = b.makeStructType(buffer_container_member_types,
            is_vert ? "vertexDataType" : "fragmentDataType");

        // OpenGL takes SPIR-V 1.0, where storage buffers are uniform blocks decorated BufferBlock
        const bool is_opengl_spirv = !translation_state.is_vulkan && !translation_state.is_target_glsl;
        b.addDecoration(buffer_container_type, is_opengl_spirv ? spv::DecorationBufferBlock : spv::DecorationBlock);
        if (translation_state.is_target_glsl) {
            b.addDecoration(buffer_container_type, spv::DecorationGLSLShared);
        }

        spv_params.buffer_container = b.createVariable(spv::NoPrecision, is_opengl_spirv ? spv::StorageClassUniform : spv::StorageClassStorageBuffer, buffer_container_type,
            is_vert ? "vertexData" : "fragmentData");

        b.addDecoration(spv_params.buffer_container, spv::DecorationRestrict);
        b.addDecoration(spv_params.buffer_container, spv::DecorationNonWritable);
        const int ssbo_binding = (is_vert ? 0 : 1) + (translation_state.is_vulkan ? 2 : 0);
        b.addDecoration(spv_params.buffer_container, spv::DecorationBinding, ssbo_binding);
        if (translation_state.is_vulkan)
            b.addDecoration(spv_params.buffer_container, spv::DecorationDescriptorSet, 0);

        for (auto &[index, buffer] : spv_params.buffers) {
            const std::string member_name = fmt::format("buffer{}", index);
            b.addMemberDecoration(buffer_container_type, buffer.index_in_container, spv::DecorationOffset, buffer.base);
            b.addMemberName(buffer_container_type, buffer.index_in_container, member_name.c_str());
        }
    }

    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id uvec2 = b.makeVectorType(u32, 2);
    const spv::Id vec2 = b.makeVectorType(f32, 2);
    spv::Id buffer_addresses_type = 0;
    if (buffer_count > 0) {
        buffer_addresses_type = b.makeArrayType(uvec2, b.makeUintConstant(buffer_count), 0);
        // we are using the standard layout, so only an 8-bytes stride
        b.addDecoration(buffer_addresses_type, spv::DecorationArrayStride, 8);
    }
    spv::Id viewport_fields_type = 0;
    if (texture_count > 0) {
        viewport_fields_type = b.makeArrayType(vec2, b.makeUintConstant(texture_count), 0);
        // we are using the standard layout, so only an 8-bytes stride
        b.addDecoration(viewport_fields_type, spv::DecorationArrayStride, 8);
    }

    spv::Id render_buf_type;
    int curr_field_id = 0;

    const uint16_t uniform_buffer_count = features.enable_memory_mapping ? buffer_count : 0;
    const uint16_t uniform_texture_count = features.use_texture_viewport ? texture_count : 0;

    if (program_type == SceGxmProgramType::Vertex) {
        // Create the default reg uniform buffer
        std::vector<spv::Id> uniform_composition = { v4, f32, f32, f32, f32, f32, f32, f32, f32, f32, f32, f32, f32, f32, f32 };
        if (uniform_buffer_count > 0)
            uniform_composition.push_back(buffer_addresses_type);
        if (uniform_texture_count > 0) {
            uniform_composition.push_back(viewport_fields_type);
            uniform_composition.push_back(viewport_fields_type);
        }

        render_buf_type = b.makeStructType(uniform_composition, "GxmRenderVertBufferBlock");
        b.addDecoration(render_buf_type, spv::DecorationBlock);
        if (translation_state.is_target_glsl)
            b.addDecoration(render_buf_type, spv::DecorationGLSLShared);

#define ADD_VERT_UNIFORM_MEMBER(name)                                                                                                             \
    curr_field_id++;                                                                                                                              \
    b.addMemberDecoration(render_buf_type, VERT_UNIFORM_##name, spv::DecorationOffset, static_cast<int>(offsetof(RenderVertUniformBlock, name))); \
    b.addMemberName(render_buf_type, VERT_UNIFORM_##name, #name)

        ADD_VERT_UNIFORM_MEMBER(viewport_flip);
        ADD_VERT_UNIFORM_MEMBER(viewport_flag);
        ADD_VERT_UNIFORM_MEMBER(screen_width);
        ADD_VERT_UNIFORM_MEMBER(screen_height);
        ADD_VERT_UNIFORM_MEMBER(z_offset);
        ADD_VERT_UNIFORM_MEMBER(z_scale);
        ADD_VERT_UNIFORM_MEMBER(unclamped_depth);
        ADD_VERT_UNIFORM_MEMBER(viewport_x_offset);
        ADD_VERT_UNIFORM_MEMBER(viewport_y_offset);
        ADD_VERT_UNIFORM_MEMBER(viewport_x_scale);
        ADD_VERT_UNIFORM_MEMBER(viewport_y_scale);
        ADD_VERT_UNIFORM_MEMBER(line_width);
        ADD_VERT_UNIFORM_MEMBER(units_per_pixel);
        ADD_VERT_UNIFORM_MEMBER(vita_depth);
        ADD_VERT_UNIFORM_MEMBER(corner_size);

#undef ADD_VERT_UNIFORM_MEMBER
#define ADD_EXT_UNIFORM_MEMBER(name)                                                                                                                                                \
    spv_params.name##_id = curr_field_id;                                                                                                                                           \
    b.addMemberDecoration(render_buf_type, curr_field_id, spv::DecorationOffset, RenderVertUniformBlockExtended::get_##name##_offset(uniform_buffer_count, uniform_texture_count)); \
    b.addMemberName(render_buf_type, curr_field_id++, #name)

        if (uniform_buffer_count > 0) {
            ADD_EXT_UNIFORM_MEMBER(buffer_addresses);
        }
        if (uniform_texture_count > 0) {
            ADD_EXT_UNIFORM_MEMBER(viewport_ratio);
            ADD_EXT_UNIFORM_MEMBER(viewport_offset);
        }

#undef ADD_EXT_UNIFORM_MEMBER

        translation_state.render_info_id = b.createVariable(spv::NoPrecision, spv::StorageClassUniform, render_buf_type, "renderVertInfo");

        b.addDecoration(translation_state.render_info_id, spv::DecorationBinding, translation_state.is_vulkan ? 0 : 2);
        if (translation_state.is_vulkan)
            b.addDecoration(translation_state.render_info_id, spv::DecorationDescriptorSet, 0);
    }

    if (program_type == SceGxmProgramType::Fragment) {
        std::vector<spv::Id> uniform_composition = { f32, f32, f32, f32, f32, f32, f32, b.makeUintType(32), b.makeUintType(32), b.makeUintType(32), f32 };
        // the words of lod_info are members of their own, an array would need the stride of std140
        uniform_composition.insert(uniform_composition.end(), 4, b.makeUintType(32));
        uniform_composition.push_back(b.makeUintType(32));
        if (uniform_buffer_count > 0)
            uniform_composition.push_back(buffer_addresses_type);
        if (uniform_texture_count > 0) {
            uniform_composition.push_back(viewport_fields_type);
            uniform_composition.push_back(viewport_fields_type);
        }

        render_buf_type = b.makeStructType(uniform_composition, "GxmRenderFragBufferBlock");

        b.addDecoration(render_buf_type, spv::DecorationBlock);
        if (translation_state.is_target_glsl)
            b.addDecoration(render_buf_type, spv::DecorationGLSLShared);

#define ADD_FRAG_UNIFORM_MEMBER(name)                                                                                                             \
    curr_field_id++;                                                                                                                              \
    b.addMemberDecoration(render_buf_type, FRAG_UNIFORM_##name, spv::DecorationOffset, static_cast<int>(offsetof(RenderFragUniformBlock, name))); \
    b.addMemberName(render_buf_type, FRAG_UNIFORM_##name, #name)

        ADD_FRAG_UNIFORM_MEMBER(back_disabled);
        ADD_FRAG_UNIFORM_MEMBER(front_disabled);
        ADD_FRAG_UNIFORM_MEMBER(writing_mask);
        ADD_FRAG_UNIFORM_MEMBER(use_raw_image);
        ADD_FRAG_UNIFORM_MEMBER(res_multiplier);
        ADD_FRAG_UNIFORM_MEMBER(is_srgb);
        ADD_FRAG_UNIFORM_MEMBER(surface_lod);
        ADD_FRAG_UNIFORM_MEMBER(surface_mask);
        ADD_FRAG_UNIFORM_MEMBER(low_byte_mask);
        ADD_FRAG_UNIFORM_MEMBER(bilinear_mask);
        ADD_FRAG_UNIFORM_MEMBER(line_width);
        for (int word = 0; word < 4; word++) {
            curr_field_id++;
            b.addMemberDecoration(render_buf_type, FRAG_UNIFORM_lod_info + word, spv::DecorationOffset, static_cast<int>(offsetof(RenderFragUniformBlock, lod_info) + word * sizeof(uint32_t)));
            b.addMemberName(render_buf_type, FRAG_UNIFORM_lod_info + word, fmt::format("lod_info{}", word).c_str());
        }
        ADD_FRAG_UNIFORM_MEMBER(level_filter_mask);

#undef ADD_FRAG_UNIFORM_MEMBER
        // the resolution multiplier does not require a high precision
        b.addMemberDecoration(render_buf_type, FRAG_UNIFORM_res_multiplier, spv::DecorationRelaxedPrecision);

#define ADD_EXT_UNIFORM_MEMBER(name)                                                                                                                                                \
    spv_params.name##_id = curr_field_id;                                                                                                                                           \
    b.addMemberDecoration(render_buf_type, curr_field_id, spv::DecorationOffset, RenderFragUniformBlockExtended::get_##name##_offset(uniform_buffer_count, uniform_texture_count)); \
    b.addMemberName(render_buf_type, curr_field_id++, #name)

        if (uniform_buffer_count > 0) {
            ADD_EXT_UNIFORM_MEMBER(buffer_addresses);
        }
        if (uniform_texture_count > 0) {
            ADD_EXT_UNIFORM_MEMBER(viewport_ratio);
            ADD_EXT_UNIFORM_MEMBER(viewport_offset);
        }

#undef ADD_EXT_UNIFORM_MEMBER

        translation_state.render_info_id = b.createVariable(spv::NoPrecision, spv::StorageClassUniform, render_buf_type, "renderFragInfo");

        b.addDecoration(translation_state.render_info_id, spv::DecorationBinding, translation_state.is_vulkan ? 1 : 3);
        if (translation_state.is_vulkan)
            b.addDecoration(translation_state.render_info_id, spv::DecorationDescriptorSet, 0);

        if (translation_state.is_vulkan && ((reads_frag_color(program, *translation_state.hints) && features.should_use_shader_interlock()) || translation_state.hints->shader_blend != 0)) {
            // specialization constant for shader interlock, and for a shader that blends to know if the host encodes what it outputs:
            // layout (constant_id = GAMMA_CORRECTION_SPECIALIZATION_ID) const bool is_srgb = false;
            spv_params.is_srgb_constant = b.makeBoolConstant(false, true);
            b.addDecoration(spv_params.is_srgb_constant, spv::DecorationSpecId, static_cast<int>(GAMMA_CORRECTION_SPECIALIZATION_ID));
            b.addName(spv_params.is_srgb_constant, "is_srgb");
        }
    }

    spv_params.render_info_id = translation_state.render_info_id;
    spv_params.reads_frag_color = reads_frag_color(program, *translation_state.hints);

    for (const auto &buffer : program_input.uniform_buffers) {
        int host_idx = convert_buffer_idx_to_host(buffer.index);
        if (buffer.reg_block_size > 0) {
            if (features.enable_memory_mapping) {
                Operand dest{
                    .num = static_cast<uint16_t>(buffer.reg_start_offset),
                    .bank = RegisterBank::SECATTR,
                    .type = DataType::F32,
                };
                const uint32_t copy_size = std::min(buffer.reg_block_size, REG_SA_COUNT - buffer.reg_start_offset);
                usse::utils::buffer_address_access(b, spv_params, utils, features, dest, 0, b.makeIntConstant(0), sizeof(uint32_t), copy_size, host_idx);
            } else {
                const uint32_t reg_block_size_in_f32v = std::min<uint32_t>(buffer.reg_block_size + 3, REG_SA_COUNT) / 4;
                const SpirvUniformBufferInfo &buffer_info = spv_params.buffers.at(host_idx);
                const auto spv_buffer = utils::create_access_chain(b, b.getStorageClass(spv_params.buffer_container), spv_params.buffer_container,
                    { b.makeIntConstant(buffer_info.index_in_container) });
                copy_uniform_block_to_register(b, spv_params.uniforms, spv_buffer, buffer.reg_start_offset, reg_block_size_in_f32v, static_cast<int>(buffer_info.size / 16));
            }
        }
    }

    const auto add_var_to_reg = [&](const Input &input, const std::string &name, std::uint16_t semantic, bool pa, bool regformat, std::int32_t location, std::uint32_t index) {
        spv::Id param_type = get_param_type(b, input);
        const int type_size = get_data_type_size(input.type);
        DataType input_type = input.type;

        if (!features.support_scaled_attribute_formats
            && (input_type == DataType::F32 || input_type == DataType::F16)) {
            // find the matching attribute
            SceGxmAttributeFormat format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            for (const auto &attribute : *translation_state.hints->attributes) {
                if (attribute.regIndex == index) {
                    format = static_cast<SceGxmAttributeFormat>(attribute.format);
                }
            }

            // is it a scaled attribute (get the sign at the same time)
            bool is_signed = false;
            bool is_scaled;
            switch (format) {
            case SCE_GXM_ATTRIBUTE_FORMAT_S8:
            case SCE_GXM_ATTRIBUTE_FORMAT_S16:
                is_signed = true;
                [[fallthrough]];
            case SCE_GXM_ATTRIBUTE_FORMAT_U8:
            case SCE_GXM_ATTRIBUTE_FORMAT_U16:
                is_scaled = true;
                break;

            default:
                is_scaled = false;
            }

            if (is_scaled) {
                // the input is an integer and not a float
                // modify the types accordingly
                if (input_type == DataType::F16)
                    input_type = is_signed ? DataType::INT16 : DataType::UINT16;
                else
                    input_type = is_signed ? DataType::INT32 : DataType::UINT32;
                param_type = is_signed ? b.makeIntType(32) : b.makeUintType(32);
                if (input.generic_type == GenericType::VECTOR)
                    param_type = utils::make_vector_or_scalar_type(b, param_type, input.component_count);
            }
        }

        spv::Id var;
        VarToReg var_to_reg = {};
        var_to_reg.pa = pa;
        var_to_reg.offset = input.offset;
        var_to_reg.convert_to_float = (input_type != input.type);
        if (regformat) {
            DataType unsigned_matching_type;
            if (type_size == 1)
                unsigned_matching_type = DataType::UINT8;
            else if (type_size == 2)
                unsigned_matching_type = DataType::UINT16;
            else
                unsigned_matching_type = DataType::UINT32;

            int num_comp = input.array_size * input.component_count;
            if (input.type == DataType::C10)
                // this is 10-bit and not 8-bit
                num_comp = (num_comp * 10 + 7) / 8;

            spv::Id type;
            if (num_comp > 4) {
                // a matrix is being sent, pack everything into an array of vec4
                const int num_vec4 = (num_comp + 3) / 4;
                type = b.makeArrayType(b.makeVectorType(u32, 4), b.makeUintConstant(num_vec4), 0);
            } else {
                type = utils::make_vector_or_scalar_type(b, u32, num_comp);
            }
            var = b.createVariable(spv::NoPrecision, spv::StorageClassInput, type, name.c_str());

            var_to_reg.size = num_comp;
            var_to_reg.dtype = unsigned_matching_type;
        } else {
            var = b.createVariable(spv::NoPrecision, spv::StorageClassInput, param_type, name.c_str());

            var_to_reg.size = input.array_size * input.component_count;
            var_to_reg.dtype = input_type;
        }

        var_to_reg.var = var;
        translation_state.var_to_regs.push_back(var_to_reg);

        switch (semantic) {
        case SCE_GXM_PARAMETER_SEMANTIC_INDEX:
            if (translation_state.is_vulkan)
                b.addDecoration(var, spv::DecorationBuiltIn, spv::BuiltInVertexIndex);
            else
                b.addDecoration(var, spv::DecorationBuiltIn, spv::BuiltInVertexId);
            break;

        case SCE_GXM_PARAMETER_SEMANTIC_INSTANCE:
            if (translation_state.is_vulkan)
                // InstanceIndex = InstanceId - BaseInstance, but BaseInstance is always 0 for gxm
                b.addDecoration(var, spv::DecorationBuiltIn, spv::BuiltInInstanceIndex);
            else
                b.addDecoration(var, spv::DecorationBuiltIn, spv::BuiltInInstanceId);
            break;

        default:
            if (location != -1) {
                b.addDecoration(var, spv::DecorationLocation, location);
            }
        }

        translation_state.interfaces.push_back(var);
    };

    for (const auto &sampler : program_input.samplers) {
        const auto sampler_spv_var = create_param_sampler(b, (program.is_vertex() ? "vertTex_" : "fragTex_") + sampler.name, (sampler.is_cube ? spv::DimCube : spv::Dim2D));
        const SceGxmTextureFormat texture_format = translation_state.is_fragment ? translation_state.hints->fragment_textures[sampler.index] : translation_state.hints->vertex_textures[sampler.index];
        samplers[sampler.index] = {
            sampler_spv_var,
            sampler.index,
            get_texture_component_type(texture_format),
            get_texture_component_count(texture_format),
            sampler.is_cube
        };

        if (translation_state.is_vulkan) {
            b.addDecoration(sampler_spv_var, spv::DecorationBinding, sampler.index);
            b.addDecoration(sampler_spv_var, spv::DecorationDescriptorSet, program.is_vertex() ? 2 : 3);
        } else {
            // Prefer smaller slot index for fragments since they are gonna be used frequently.
            b.addDecoration(sampler_spv_var, spv::DecorationBinding, sampler.index + (program.is_vertex() ? SCE_GXM_MAX_TEXTURE_UNITS : 0));
        }
    }

    // Log parameters
    for (size_t i = 0; i < program.parameter_count; ++i) {
        const SceGxmProgramParameter &parameter = gxp_parameters[i];
        if (parameter.category == SCE_GXM_PARAMETER_CATEGORY_UNIFORM || parameter.category == SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) {
            bool is_uniform = parameter.category == SCE_GXM_PARAMETER_CATEGORY_UNIFORM;
            std::string var_name = gxp::parameter_name(parameter);

            auto container = gxp::get_container_by_index(program, parameter.container_index);
            std::uint32_t offset = parameter.resource_index;

            if (container && is_uniform) {
                offset = container->base_sa_offset + parameter.resource_index;
            }

            const auto [store_type, param_type_name] = shader::get_parameter_type_store_and_name(parameter.type);
            std::string param_log = fmt::format("[{} + {}] {}a{} = ({}{}) {}",
                gxp::get_container_name(parameter.container_index), parameter.resource_index,
                is_uniform ? "s" : "p", offset, param_type_name, parameter.component_count, var_name);

            if (parameter.array_size > 1) {
                param_log += fmt::format("[{}]", parameter.array_size);
            }

            LOG_DEBUG(param_log);
        }
    }

    // create thread buffer if it is being used
    if (program.thread_buffer_count > 0) {
        // there are 4 cores, each having 4 pipelines, assume the thread buffer is evenly divided
        // between all of them and each pipeline only does things in its segment
        const uint32_t size_in_f32 = program.thread_buffer_count / (4 * 4 * sizeof(float));
        spv::Id thread_buffer = b.makeArrayType(f32, b.makeUintConstant(size_in_f32), sizeof(float));

        spv_params.thread_buffer = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, thread_buffer, "thread_buffer");
    }

    int32_t in_fcount_allocated = 0;
    const bool has_texture_buffer = program.texture_buffer_count > 0;

    for (const auto &input : program_input.inputs) {
        std::visit(overloaded{
                       [&](const LiteralInputSource &s) {
                           const uint32_t bits = std::bit_cast<uint32_t>(s.data);
                           const bool needs_bitcast = ((bits & 0x7F800000u) == 0 && (bits & 0x007FFFFFu) != 0) || ((bits & 0x7F800000u) == 0x7F800000u);
                           const spv::Id lit = needs_bitcast
                               ? b.createUnaryOp(spv::OpBitcast, f32, b.makeUintConstant(bits))
                               : b.makeFloatConstant(s.data);
                           literal_pairs.emplace_back(input.offset, lit);
                           // Pair sort automatically sort offset for us
                           std::ranges::sort(literal_pairs);
                       },
                       [&](const UniformBufferInputSource &s) {
                           if (s.index == SCE_GXM_TEXTURE_BUFFER) {
                               spv_params.texture_buffer_sa_offset = input.offset;
                               spv_params.texture_buffer_base = s.base;
                           } else if (s.index == SCE_GXM_LITERAL_BUFFER) {
                               spv_params.literal_buffer_sa_offset = input.offset;
                               spv_params.literal_buffer_base = s.base;
                           } else if (s.index == SCE_GXM_THREAD_BUFFER) {
                               spv_params.thread_buffer_sa_offset = input.offset;
                               spv_params.thread_buffer_base = s.base;
                           } else {
                               Operand reg;
                               reg.bank = RegisterBank::SECATTR;
                               reg.num = input.offset;
                               reg.type = DataType::INT32;
                               uint32_t base;

                               int index = convert_buffer_idx_to_host(s.index);

                               if (features.enable_memory_mapping) {
                                   // encode the index in the upper 4 bits
                                   base = (index << 28) + s.base;
                               } else {
                                   base = buffer_bases[index] + s.base;
                               }
                               utils::store(b, spv_params, utils, features, reg, b.makeIntConstant(base), 0b1, 0);
                           }
                       },
                       [&](const DependentSamplerInputSource &s) {
                           const auto &spv_sampler = samplers.at(s.index);
                           spv_params.samplers.emplace(input.offset, spv_sampler);

                           if (has_texture_buffer && s.layout_position == 0) {
                               // store the index in the first texture register to track it
                               Operand reg;
                               reg.bank = RegisterBank::SECATTR;
                               reg.num = input.offset;
                               reg.type = DataType::INT32;
                               utils::store(b, spv_params, utils, features, reg, b.makeIntConstant(s.index), 0b1, 0);
                           }
                       },
                       [&](const AttributeInputSource &s) {
                           add_var_to_reg(input, s.name, s.semantic, true, s.regformat, in_fcount_allocated / 4, s.index);
                           in_fcount_allocated += ((input.array_size * input.component_count + 3) / 4 * 4);
                       } },
            input.source);
    }

    if (has_texture_buffer) {
        // we need to get an access to all the samplers
        // easiest way it to store them in the sampler map, sa register go up to 128, so store them after this limit
        for (auto &sampler : samplers)
            spv_params.samplers.emplace(REG_SA_COUNT + sampler.first, sampler.second);
    }

    if (!translation_state.is_fragment && (in_fcount_allocated == 0) && (program.primary_reg_count != 0)) {
        // Using hint to create attribute. Looks like attribute with F32 types are stripped, otherwise
        // whole shader symbols are kept...
        if (translation_state.hints->attributes) {
            LOG_INFO("Shader stripped all symbols, trying to use hint attributes");

            const auto &attributes = translation_state.hints->attributes;
            for (std::size_t i = 0; i < attributes->size(); i++) {
                Input inp;
                inp.offset = attributes->at(i).regIndex;
                inp.bank = RegisterBank::PRIMATTR;
                inp.generic_type = GenericType::VECTOR;
                inp.type = DataType::F32;
                inp.component_count = 4;
                inp.array_size = (attributes->at(i).componentCount + 3) >> 2;

                add_var_to_reg(inp, fmt::format("attribute{}", i), 0, true, false, static_cast<std::int32_t>(i), inp.offset);
            }
        }
    }

    // We should avoid ugly and long GLSL code generated. Also, inefficient SPIR-V code.
    // Packing literals into vector may help solving this.
    if (!literal_pairs.empty()) {
        std::uint32_t composite_base = literal_pairs[0].first;

        std::vector<spv::Id> constituents;
        constituents.push_back(literal_pairs[0].second);

        auto create_new_literal_pack = [&]() {
            // Create new literal composite
            spv::Id composite_var;
            if (constituents.size() > 1) {
                const bool all_const = std::ranges::all_of(constituents, [&](spv::Id id) { return b.isConstant(id); });
                const spv::Id vec_type = b.makeVectorType(f32_type, static_cast<int>(constituents.size()));
                composite_var = all_const
                    ? b.makeCompositeConstant(vec_type, constituents)
                    : b.createCompositeConstruct(vec_type, constituents);
            } else {
                composite_var = constituents[0];
            }
            create_input_variable(b, spv_params, utils, features, translation_state, nullptr, RegisterBank::SECATTR, composite_base, spv::NoResult,
                static_cast<int>(constituents.size()), composite_var);
        };

        for (std::uint32_t i = 1; i < program.literals_count; i++) {
            // Detect sequence literals.
            if (literal_pairs[i].first == composite_base + constituents.size() && constituents.size() < 4) {
                constituents.push_back(literal_pairs[i].second);
            } else {
                // The sequence ended. Create new literal pack.
                create_new_literal_pack();

                // Reset and set new base
                composite_base = literal_pairs[i].first;
                constituents.clear();
                constituents.push_back(literal_pairs[i].second);
            }
        }

        // Is there any constituents left ? We should create a literal pack if there is.
        if (!constituents.empty()) {
            create_new_literal_pack();
        }
    }

    if (translation_state.is_fragment) {
        create_fragment_inputs(b, spv_params, utils, features, translation_state, texture_queries, samplers, program);
        spv_params.frag_coord_id = translation_state.frag_coord_id;
        spv_params.front_facing_id = translation_state.front_facing_id;
#ifdef __ANDROID__
        spv_params.use_surface_lod = translation_state.is_vulkan;
#else
        spv_params.use_surface_lod = true;
#endif
    }

    return spv_params;
}

static void generate_shader_body(spv::Builder &b, const SpirvShaderParameters &parameters, const SceGxmProgram &program,
    const FeatureState &features, utils::SpirvUtilFunctions &utils, spv::Function *begin_hook_func, spv::Function *end_hook_func,
    const NonDependentTextureQueryCallInfos &texture_queries, const spv::Id render_info_id, spv::Function *spv_func_main, std::vector<spv::Id> &interfaces) {
    // Do texture queries
    usse::convert_gxp_usse_to_spirv(b, program, features, parameters, utils, begin_hook_func, end_hook_func, texture_queries, render_info_id, spv_func_main, interfaces);
}

static void discard_masked_fragments(spv::Builder &b, const TranslationState &translate_state) {
    spv::Id current_coord = translate_state.frag_coord_id;
    spv::Id i32 = b.makeIntegerType(32, true);
    spv::Id v2i32 = b.makeVectorType(i32, 2);
    current_coord = b.createUnaryOp(spv::OpConvertFToS, b.makeVectorType(i32, 4), b.createLoad(current_coord, spv::NoPrecision));
    current_coord = b.createOp(spv::OpVectorShuffle, v2i32, { { true, current_coord }, { true, current_coord }, { false, 0 }, { false, 1 } });

    spv::Id sampled_type = b.makeFloatType(32);
    spv::Id v4 = b.makeVectorType(sampled_type, 4);
    spv::Id texel;
    if (translate_state.mask_is_sampled) {
        const spv::Id image_type = b.makeImageType(sampled_type, spv::Dim2D, false, false, false, 1, spv::ImageFormatUnknown);
        const spv::Id image = b.createUnaryOp(spv::OpImage, image_type, b.createLoad(translate_state.mask_id, spv::NoPrecision));
        texel = b.createOp(spv::OpImageFetch, v4, { { true, image }, { true, current_coord }, { false, spv::ImageOperandsLodMask }, { true, b.makeIntConstant(0) } });
    } else {
        texel = b.createOp(spv::OpImageRead, v4, { b.createLoad(translate_state.mask_id, spv::NoPrecision), current_coord });
    }
    spv::Id rezero = b.makeFloatConstant(0.5f);
    spv::Id zero = b.makeCompositeConstant(v4, { rezero, rezero, rezero, rezero });
    spv::Id pred = b.createOp(spv::OpFOrdLessThan, b.makeVectorType(b.makeBoolType(), 4), { texel, zero });
    spv::Id pred2 = b.createUnaryOp(spv::OpAll, b.makeBoolType(), pred);
    spv::Builder::If cond_builder(pred2, spv::SelectionControlMaskNone, b);
    b.makeStatementTerminator(spv::OpKill, "discard");
    cond_builder.makeEndIf();
}

// A Vita keeps the colors of the corners its clipper makes as 8 bits: the nearest of them, over 255
static spv::Id keep_as_8_bits(spv::Builder &b, spv::Id glsl, spv::Id color) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id boolean = b.makeBoolType();
    const auto splat = [&](float value) { return b.makeCompositeConstant(v4, std::vector<spv::Id>(4, b.makeFloatConstant(value))); };
    color = b.createBuiltinCall(v4, glsl, GLSLstd450FClamp, { color, splat(0.0f), splat(1.0f) });
    color = b.createBuiltinCall(v4, glsl, GLSLstd450Floor, { b.createBinOp(spv::OpFAdd, v4, b.createBinOp(spv::OpVectorTimesScalar, v4, color, b.makeFloatConstant(255.0f)), splat(0.5f)) });
    // over 255, rounded to the nearest float: its bits are those of the 8 bits again and again, which a division of
    // the host may not give
    const spv::Id uv4 = b.makeVectorType(b.makeUintType(32), 4);
    const auto every = [&](uint32_t value) { return b.makeCompositeConstant(uv4, std::vector<spv::Id>(4, b.makeUintConstant(value))); };
    const auto op = [&](spv::Op code, spv::Id p, spv::Id q) { return b.createBinOp(code, uv4, p, q); };
    const spv::Id level = b.createUnaryOp(spv::OpConvertFToU, uv4, color);
    const spv::Id repeated = op(spv::OpIMul, level, every(0x01010101));
    const spv::Id top = b.createBuiltinCall(uv4, glsl, GLSLstd450UMax, { b.createBuiltinCall(uv4, glsl, GLSLstd450FindUMsb, { repeated }), every(24) });
    const spv::Id shift = op(spv::OpISub, top, every(23));
    spv::Id mantissa = op(spv::OpShiftRightLogical, repeated, shift);
    mantissa = op(spv::OpIAdd, mantissa, op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, repeated, op(spv::OpISub, shift, every(1))), every(1)));
    const spv::Id carried = op(spv::OpShiftRightLogical, mantissa, every(24));
    const spv::Id exponent = op(spv::OpIAdd, op(spv::OpIAdd, top, every(127 - 32)), carried);
    const spv::Id bits = op(spv::OpBitwiseOr, op(spv::OpShiftLeftLogical, exponent, every(23)), op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, mantissa, carried), every(0x7FFFFF)));
    const spv::Id none = b.createBinOp(spv::OpIEqual, b.makeVectorType(boolean, 4), level, every(0));
    return b.createUnaryOp(spv::OpBitcast, v4, b.createTriOp(spv::OpSelect, uv4, none, every(0), bits));
}

// A Vita clips a triangle to its guard band before it interpolates: in clip space, where x and y are within 1.5 w,
// which for the viewport of the whole surface is a quarter of the surface around it. So the triangle a pixel is
// interpolated over is one of those the clip made, and this shader makes the same ones. Measured on a Vita, through
// the depth it stores at the corners it makes and through the colors of whole frames:
// - it first puts the three corners in the order of how far they are above or below the middle, the nearest first;
// - the top or the bottom of the band, one side, the other of the top and the bottom and the other side then cut the
//   polygon in turn, the top before the bottom and the right before the left unless no corner is beyond the first of
//   the two. Each starts its result with the first corner inside;
// - every corner of the polygon is kept as how much of each corner of the triangle it is. A corner is as far inside a
//   side as these weights times the distances of the corners of the triangle add up to, a corner made between one
//   inside by d and one outside by e has (d times the weights of the outer one + e times those of the inner one)
//   times the reciprocal of d + e, and its x, y, w and inputs are its weights times those of the corners of the
//   triangle, with the multiplier, the adder and the reciprocal of the clipper (see vita_clip.h). The coordinate it
//   was cut at is 1.5 times its w, and its colors are kept as 8 bits;
// - the polygon is drawn as a strip of its corners 0, 1, n - 1, 2, n - 2 and so on.
// The weights do not add up to 1 exactly, so the w of a corner made from corners of the same w is a little off,
// which is enough for a Vita to interpolate the triangles it is in with perspective.
GeneratedShader create_vita_iterator_geometry_shader(const std::vector<uint32_t> &locations, bool with_corners, bool with_depth, bool window_depth, bool with_point_size, Target target) {
    spv::SpvBuildLogger logger;
    spv::Builder b(spv::Spv_1_0, 0x1337 << 12, &logger);
    b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
    b.addCapability(spv::CapabilityGeometry);
    spv::Function *entry = b.makeEntryPoint("main_gs");
    const spv::Id glsl = b.import("GLSL.std.450");

    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id boolean = b.makeBoolType();
    const spv::Id v2 = b.makeVectorType(f32, 2);
    const spv::Id v3 = b.makeVectorType(f32, 3);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id three = b.makeUintConstant(3);
    std::vector<spv::Id> interfaces;

    // gl_in[].gl_Position and gl_Position, and with_point_size the size of a point, which the vertex shader gives on
    // Vulkan for the corners of triangles drawn as points (see RenderVertUniformBlock::corner_size)
    const std::vector<spv::Id> per_vertex = with_point_size ? std::vector<spv::Id>{ v4, f32 } : std::vector<spv::Id>{ v4 };
    const spv::Id in_block = b.makeStructType(per_vertex, "gl_PerVertex");
    b.addDecoration(in_block, spv::DecorationBlock);
    b.addMemberName(in_block, 0, "gl_Position");
    b.addMemberDecoration(in_block, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
    const spv::Id gl_in = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeArrayType(in_block, three, 0), "gl_in");
    const spv::Id out_block = b.makeStructType(per_vertex, "gl_PerVertex_out");
    b.addDecoration(out_block, spv::DecorationBlock);
    b.addMemberName(out_block, 0, "gl_Position");
    b.addMemberDecoration(out_block, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
    if (with_point_size) {
        b.addMemberName(in_block, 1, "gl_PointSize");
        b.addMemberDecoration(in_block, 1, spv::DecorationBuiltIn, spv::BuiltInPointSize);
        b.addMemberName(out_block, 1, "gl_PointSize");
        b.addMemberDecoration(out_block, 1, spv::DecorationBuiltIn, spv::BuiltInPointSize);
    }
    const spv::Id gl_out = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, out_block, "");
    interfaces.push_back(gl_in);
    interfaces.push_back(gl_out);

    const auto make_var = [&](spv::StorageClass storage, spv::Id type, uint32_t location, const std::string &name, spv::Decoration interpolation = spv::DecorationMax) {
        const spv::Id var = b.createVariable(spv::NoPrecision, storage, type, name.c_str());
        b.addDecoration(var, spv::DecorationLocation, location);
        if (interpolation != spv::DecorationMax)
            b.addDecoration(var, interpolation);
        interfaces.push_back(var);
        return var;
    };

    // the inputs the fragment shader takes, passed on, and their values at the corners
    const uint32_t count = with_corners ? static_cast<uint32_t>(locations.size()) : 0;
    std::vector<std::pair<spv::Id, spv::Id>> passed;
    for (const uint32_t location : locations)
        passed.emplace_back(make_var(spv::StorageClassInput, b.makeArrayType(v4, three, 0), location, fmt::format("in{}", location)),
            make_var(spv::StorageClassOutput, v4, location, fmt::format("out{}", location)));
    std::pair<spv::Id, spv::Id> depth{ spv::NoResult, spv::NoResult };
    if (window_depth)
        depth = { make_var(spv::StorageClassInput, b.makeArrayType(v2, three, 0), 15, "in_depth", spv::DecorationNoPerspective),
            make_var(spv::StorageClassOutput, v2, 15, "out_depth", spv::DecorationNoPerspective) };
    const spv::Id position = make_var(spv::StorageClassInput, b.makeArrayType(v4, three, 0), VITA_POSITION_LOCATION, "vita_position");
    const spv::Id clip_in = make_var(spv::StorageClassInput, b.makeArrayType(v4, three, 0), VITA_CLIP_LOCATION, "vita_clip");
    const spv::Id viewport_in = make_var(spv::StorageClassInput, b.makeArrayType(v4, three, 0), VITA_VIEWPORT_LOCATION, "vita_viewport");
    std::vector<spv::Id> corners;
    for (uint32_t k = 0; with_corners && k <= count; k++)
        for (uint32_t i = 0; i < 3; i++)
            corners.push_back(make_var(spv::StorageClassOutput, v4, VITA_CORNERS_BASE_LOCATION + 3 * k + i, k < count ? fmt::format("vita_value{}_{}", k, i) : fmt::format("vita_corner{}", i), spv::DecorationFlat));
    // what the fragment shader computes the depth of a Vita from
    spv::Id vertex_depth = spv::NoResult;
    std::array<spv::Id, 3> depth_setup_vars{};
    if (with_depth) {
        vertex_depth = make_var(spv::StorageClassInput, b.makeArrayType(v2, three, 0), VITA_VERTEX_DEPTH_LOCATION, "vita_depth");
        const spv::Id iv4 = b.makeVectorType(i32, 4);
        for (uint32_t i = 0; i < 3; i++)
            depth_setup_vars[i] = make_var(spv::StorageClassOutput, iv4, VITA_DEPTH_LOCATIONS[i], fmt::format("vita_depth{}", i), spv::DecorationFlat);
    }

    const auto load_at = [&](spv::Id array, int index) {
        return b.createLoad(utils::create_access_chain(b, spv::StorageClassInput, array, { b.makeIntConstant(index) }), spv::NoPrecision);
    };
    const auto local = [&](spv::Id type, const char *name) { return b.createVariable(spv::NoPrecision, spv::StorageClassFunction, type, name); };
    const auto load = [&](spv::Id var) { return b.createLoad(var, spv::NoPrecision); };
    const auto element = [&](spv::Id array, spv::Id index) { return utils::create_access_chain(b, spv::StorageClassFunction, array, { index }); };
    const auto part = [&](spv::Id v, int i) { return b.createCompositeExtract(v, f32, i); };
    const auto number = [&](float value) { return b.makeFloatConstant(value); };
    const auto whole = [&](int value) { return b.makeIntConstant(value); };
    const auto both = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalAnd, boolean, p, q); };
    const auto either = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalOr, boolean, p, q); };
    const auto less = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpFOrdLessThan, boolean, p, q); };
    const auto same = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpFOrdEqual, boolean, p, q); };
    const auto vector_of = [&](int size) { return size == 1 ? f32 : b.makeVectorType(f32, size); };
    const auto pick = [&](int size, spv::Id condition, spv::Id p, spv::Id q) {
        if (size > 1)
            condition = b.createCompositeConstruct(b.makeVectorType(boolean, size), std::vector<spv::Id>(size, condition));
        return b.createTriOp(spv::OpSelect, vector_of(size), condition, p, q);
    };
    const auto splat = [&](int size, spv::Id value) { return b.createCompositeConstruct(vector_of(size), std::vector<spv::Id>(size, value)); };
    const auto negated = [&](spv::Id value) { return b.createUnaryOp(spv::OpFNegate, b.getTypeId(value), value); };
    VitaClipArithmetic arithmetic;
    // 0, from what a driver cannot tell is not under it: the number of the primitive (see VitaClipArithmetic)
    const spv::Id primitive = b.createVariable(spv::NoPrecision, spv::StorageClassInput, i32, "gl_PrimitiveIDIn");
    b.addDecoration(primitive, spv::DecorationBuiltIn, spv::BuiltInPrimitiveId);
    interfaces.push_back(primitive);
    arithmetic.zero = b.createUnaryOp(spv::OpBitcast, b.makeUintType(32), b.createBuiltinCall(i32, glsl, GLSLstd450SMin, { whole(0), b.createLoad(primitive, spv::NoPrecision) }));
    const auto times = [&](spv::Id p, spv::Id q) { return create_vita_clip_multiply(b, arithmetic, p, q); };
    const auto plus = [&](spv::Id p, spv::Id q) { return create_vita_clip_add(b, glsl, arithmetic, p, q); };
    // what the corners have (vectors of size floats), each times its weight, added up as the clipper does
    const auto weighted = [&](int size, spv::Id mix, const std::array<spv::Id, 3> &at) {
        if (size == 1) {
            const spv::Id terms = times(b.createCompositeConstruct(v3, { part(mix, 0), part(mix, 1), part(mix, 2) }), b.createCompositeConstruct(v3, { at[0], at[1], at[2] }));
            return plus(plus(part(terms, 0), part(terms, 1)), part(terms, 2));
        }
        spv::Id sum = spv::NoResult;
        for (int i = 0; i < 3; i++) {
            const spv::Id term = times(splat(size, part(mix, i)), at[i]);
            sum = i == 0 ? term : plus(sum, term);
        }
        return sum;
    };
    const auto for_each = [&](spv::Id end, const std::function<void(spv::Id)> &body) {
        const spv::Id iterator = local(i32, "i");
        auto &loop = b.makeNewLoop();
        b.createStore(whole(0), iterator);
        b.createBranch(true, &loop.head);
        b.setBuildPoint(&loop.head);
        const spv::Id more = b.createBinOp(spv::OpSLessThan, boolean, load(iterator), end);
        b.createLoopMerge(&loop.merge, &loop.continue_target, spv::LoopControlMaskNone, {});
        b.createConditionalBranch(more, &loop.body, &loop.merge);
        b.setBuildPoint(&loop.body);
        body(load(iterator));
        b.createBranch(true, &loop.continue_target);
        b.setBuildPoint(&loop.continue_target);
        b.createStore(b.createBinOp(spv::OpIAdd, i32, load(iterator), whole(1)), iterator);
        b.createBranch(true, &loop.head);
        b.setBuildPoint(&loop.merge);
        b.closeLoop();
    };

    // the corners: where the vertex program left them in clip space (x, y and w), on the surface and for the host
    std::array<spv::Id, 3> clip, surface, host;
    for (int i = 0; i < 3; i++) {
        const spv::Id given = load_at(clip_in, i);
        surface[i] = load_at(position, i);
        host[i] = b.createLoad(utils::create_access_chain(b, spv::StorageClassInput, gl_in, { whole(i), whole(0) }), spv::NoPrecision);
        clip[i] = b.createCompositeConstruct(v3, { part(given, 0), part(given, 1), part(surface[i], 2) });
    }
    const spv::Id units = part(load_at(clip_in, 0), 2), host_y = part(load_at(clip_in, 0), 3);
    const spv::Id viewport = load_at(viewport_in, 0);
    const spv::Id viewport_scale = b.createCompositeConstruct(v2, { part(viewport, 0), part(viewport, 1) });
    const spv::Id viewport_offset = b.createCompositeConstruct(v2, { part(viewport, 2), part(viewport, 3) });

    // The polygon: a triangle cut by four lines has at most seven corners. Each is how much of each corner of the
    // triangle it is, then which one it is: 0 to 2 for a corner of the triangle, and 4 for one made at the top of
    // the band, 5 at the bottom, 6 at the left and 7 at the right
    const spv::Id last_slot = whole(7);
    const spv::Id mixes_type = b.makeArrayType(v4, b.makeUintConstant(8), 0);
    const spv::Id mixes[2] = { local(mixes_type, "vita_clip_mixes"), local(mixes_type, "vita_clip_mixes_next") };
    const spv::Id inside_type = b.makeArrayType(f32, b.makeUintConstant(8), 0);
    const spv::Id inside = local(inside_type, "vita_clip_inside");
    const spv::Id total_var = local(i32, "vita_clip_count"), next_total = local(i32, "vita_clip_next_count");
    // whether the order a Vita takes the corners in turns the triangle over
    const spv::Id turned = local(boolean, "vita_clip_turned");
    for (int i = 0; i < 3; i++)
        b.createStore(b.makeCompositeConstant(v4, { number(i == 0 ? 1.0f : 0.0f), number(i == 1 ? 1.0f : 0.0f), number(i == 2 ? 1.0f : 0.0f), number(static_cast<float>(i)) }), element(mixes[0], whole(i)));
    b.createStore(whole(3), total_var);
    b.createStore(b.makeBoolConstant(false), turned);

    // A triangle well within the band is not looked at further
    spv::Id near_band = b.makeBoolConstant(false);
    for (int i = 0; i < 3; i++) {
        const spv::Id reach = b.createBinOp(spv::OpFMul, f32, part(clip[i], 2), number(1.499f));
        const spv::Id within = both(b.createBinOp(spv::OpFOrdLessThanEqual, boolean, b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { part(clip[i], 0) }), reach),
            b.createBinOp(spv::OpFOrdLessThanEqual, boolean, b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { part(clip[i], 1) }), reach));
        near_band = either(near_band, b.createUnaryOp(spv::OpLogicalNot, boolean, within));
    }
    near_band = both(near_band, b.createBinOp(spv::OpFUnordNotEqual, boolean, host_y, number(0.0f)));
    spv::Builder::If may_clip(near_band, spv::SelectionControlMaskNone, b);
    {
        const spv::Id x3 = b.createCompositeConstruct(v3, { part(clip[0], 0), part(clip[1], 0), part(clip[2], 0) });
        const spv::Id y3 = b.createCompositeConstruct(v3, { part(clip[0], 1), part(clip[1], 1), part(clip[2], 1) });
        const spv::Id w3 = b.createCompositeConstruct(v3, { part(clip[0], 2), part(clip[1], 2), part(clip[2], 2) });
        // how far inside of each side of the band each corner is
        const spv::Id reach = times(splat(3, number(1.5f)), w3);
        const spv::Id from_top = plus(reach, negated(y3)), from_bottom = plus(reach, y3), from_left = plus(reach, x3), from_right = plus(reach, negated(x3));
        const auto reaches_out = [&](spv::Id distances) {
            return b.createUnaryOp(spv::OpAny, boolean, b.createBinOp(spv::OpFOrdLessThan, b.makeVectorType(boolean, 3), distances, splat(3, number(0.0f))));
        };
        const spv::Id over_top = reaches_out(from_top), beyond_right = reaches_out(from_right);
        spv::Builder::If clips(either(either(over_top, beyond_right), either(reaches_out(from_bottom), reaches_out(from_left))), spv::SelectionControlMaskNone, b);

        // the place of each corner in the order a Vita takes them in: by how far it is from the middle up or down, in
        // clip space; of two as far, the one above the middle first; of two at the same height, the one nearer the
        // middle across first
        spv::Id place[3];
        for (int i = 0; i < 3; i++) {
            place[i] = whole(0);
            for (int j = 0; j < 3; j++) {
                if (j == i)
                    continue;
                const auto away = [&](int n) { return b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { part(clip[n], 1) }); };
                const auto across = [&](int n) { return b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { part(clip[n], 0) }); };
                const spv::Id above = less(part(clip[i], 1), part(clip[j], 1));
                const spv::Id level = same(part(clip[i], 1), part(clip[j], 1));
                const spv::Id nearer_across = b.createBinOp(j < i ? spv::OpFOrdLessThanEqual : spv::OpFOrdLessThan, boolean, across(j), across(i));
                const spv::Id before = either(less(away(j), away(i)), both(same(away(j), away(i)), either(above, both(level, nearer_across))));
                place[i] = b.createBinOp(spv::OpIAdd, i32, place[i], b.createTriOp(spv::OpSelect, i32, before, whole(1), whole(0)));
            }
        }
        for (int i = 0; i < 3; i++)
            b.createStore(b.makeCompositeConstant(v4, { number(i == 0 ? 1.0f : 0.0f), number(i == 1 ? 1.0f : 0.0f), number(i == 2 ? 1.0f : 0.0f), number(static_cast<float>(i)) }), element(mixes[0], place[i]));
        // the three places keep the triangle as it is turned when they follow each other around
        const spv::Id step = b.createBinOp(spv::OpSMod, i32, b.createBinOp(spv::OpIAdd, i32, b.createBinOp(spv::OpISub, i32, place[1], place[0]), whole(3)), whole(3));
        b.createStore(b.createBinOp(spv::OpINotEqual, boolean, step, whole(1)), turned);

        // the four cuts: how far inside of the side each corner of the triangle is, then which side it is
        const spv::Id cuts = local(b.makeArrayType(v4, b.makeUintConstant(4), 0), "vita_clip_cuts");
        for (int pass = 0; pass < 4; pass++) {
            const spv::Id first_of_two = (pass & 1) ? beyond_right : over_top;
            // top or bottom, right or left, then the other of each
            const spv::Id chosen = pass == 0 ? from_top : (pass == 1 ? from_right : (pass == 2 ? from_bottom : from_left));
            const spv::Id other = pass == 0 ? from_bottom : (pass == 1 ? from_left : (pass == 2 ? from_top : from_right));
            const float chosen_side = pass == 0 ? 4.0f : (pass == 1 ? 7.0f : (pass == 2 ? 5.0f : 6.0f));
            const float other_side = pass == 0 ? 5.0f : (pass == 1 ? 6.0f : (pass == 2 ? 4.0f : 7.0f));
            const spv::Id distances = pick(3, first_of_two, chosen, other);
            const spv::Id side = pick(1, first_of_two, number(chosen_side), number(other_side));
            b.createStore(b.createCompositeConstruct(v4, { part(distances, 0), part(distances, 1), part(distances, 2), side }), element(cuts, whole(pass)));
        }
        for_each(whole(4), [&](spv::Id pass) {
            const spv::Id cut = load(element(cuts, pass));
            const spv::Id total = load(total_var);
            for_each(total, [&](spv::Id i) {
                b.createStore(weighted(1, load(element(mixes[0], i)), { part(cut, 0), part(cut, 1), part(cut, 2) }), element(inside, i));
            });
            b.createStore(whole(0), next_total);
            for_each(total, [&](spv::Id i) {
                // the edge from this corner to the next one
                const spv::Id next = b.createBinOp(spv::OpSMod, i32, b.createBinOp(spv::OpIAdd, i32, i, whole(1)), total);
                const spv::Id mix_a = load(element(mixes[0], i)), mix_c = load(element(mixes[0], next));
                const spv::Id inside_a = load(element(inside, i)), inside_c = load(element(inside, next));
                const spv::Id a_in = b.createBinOp(spv::OpFOrdGreaterThanEqual, boolean, inside_a, number(0.0f));
                const spv::Id c_in = b.createBinOp(spv::OpFOrdGreaterThanEqual, boolean, inside_c, number(0.0f));
                const spv::Id crossing = b.createBinOp(spv::OpLogicalNotEqual, boolean, a_in, c_in);
                const spv::Id inner = pick(1, a_in, inside_a, inside_c), outer = negated(pick(1, a_in, inside_c, inside_a));
                const spv::Id mix_in = pick(4, a_in, mix_a, mix_c), mix_out = pick(4, a_in, mix_c, mix_a);
                // the weights only: the fourth float is multiplied and added along, and replaced
                const spv::Id reciprocal = create_vita_clip_reciprocal(b, arithmetic, plus(inner, outer));
                const spv::Id made = times(plus(times(splat(4, inner), mix_out), times(splat(4, outer), mix_in)), splat(4, reciprocal));
                const spv::Id mix_made = b.createCompositeConstruct(v4, { part(made, 0), part(made, 1), part(made, 2), part(cut, 3) });
                const auto emit = [&](spv::Id mix, spv::Id condition) {
                    const spv::Id so_far = load(next_total);
                    b.createStore(mix, element(mixes[1], b.createBuiltinCall(i32, glsl, GLSLstd450SMin, { so_far, last_slot })));
                    b.createStore(b.createBinOp(spv::OpIAdd, i32, so_far, b.createTriOp(spv::OpSelect, i32, condition, whole(1), whole(0))), next_total);
                };
                emit(mix_a, a_in);
                emit(mix_made, crossing);
            });
            b.createStore(b.createBuiltinCall(i32, glsl, GLSLstd450SMin, { load(next_total), last_slot }), total_var);
            b.createStore(load(mixes[1]), mixes[0]);
        });
        clips.makeEndIf();
    }
    may_clip.makeEndIf();

    // what each corner of the polygon has
    const spv::Id total = load(total_var);
    const spv::Id host_positions = local(mixes_type, "vita_clip_host"), surface_positions = local(mixes_type, "vita_clip_surface");
    std::vector<spv::Id> values;
    for (size_t k = 0; k < passed.size(); k++)
        values.push_back(local(mixes_type, "vita_clip_values"));
    const spv::Id window_depths = window_depth ? local(b.makeArrayType(v2, b.makeUintConstant(8), 0), "vita_clip_window_depth") : spv::NoResult;
    const spv::Id depths = with_depth ? local(inside_type, "vita_clip_depth") : spv::NoResult;
    for_each(total, [&](spv::Id corner) {
        const spv::Id mix = load(element(mixes[0], corner));
        const spv::Id which = part(mix, 3);
        const spv::Id is_made = less(number(2.5f), which);
        const auto of_triangle = [&](int size, const std::array<spv::Id, 3> &at) {
            return pick(size, less(which, number(0.5f)), at[0], pick(size, less(which, number(1.5f)), at[1], at[2]));
        };
        // in clip space, where the coordinate the corner was cut at is on the band
        const spv::Id cut = weighted(3, mix, clip);
        const spv::Id w = part(cut, 2);
        const spv::Id reach = times(number(1.5f), w);
        const auto within = [&](spv::Id value) {
            return b.createBuiltinCall(f32, glsl, GLSLstd450FMin, { b.createBuiltinCall(f32, glsl, GLSLstd450FMax, { value, negated(reach) }), reach });
        };
        const spv::Id x = pick(1, same(which, number(6.0f)), negated(reach), pick(1, same(which, number(7.0f)), reach, within(part(cut, 0))));
        const spv::Id y = pick(1, same(which, number(4.0f)), reach, pick(1, same(which, number(5.0f)), negated(reach), within(part(cut, 1))));
        // through the viewport to the surface, snapped, and back for the host, as the vertex shader does
        const spv::Id units_v2 = splat(2, units);
        spv::Id on_surface = b.createBinOp(spv::OpFDiv, v2, b.createCompositeConstruct(v2, { x, y }), splat(2, w));
        on_surface = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpFMul, v2, on_surface, viewport_scale), viewport_offset);
        on_surface = b.createBinOp(spv::OpFDiv, v2, on_surface, units_v2);
        on_surface = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpVectorTimesScalar, v2, on_surface, number(16.0f)), splat(2, number(0.5f)));
        const spv::Id snapped = b.createBinOp(spv::OpFDiv, v2, b.createBuiltinCall(v2, glsl, GLSLstd450Floor, { on_surface }), splat(2, number(16.0f)));
        spv::Id for_host = b.createBinOp(spv::OpFSub, v2, b.createBinOp(spv::OpFMul, v2, snapped, units_v2), viewport_offset);
        for_host = b.createBinOp(spv::OpVectorTimesScalar, v2, b.createBinOp(spv::OpFDiv, v2, for_host, viewport_scale), w);
        // the rest is what the host interpolates, which it does in clip space
        const spv::Id weights = b.createCompositeConstruct(v3, { part(mix, 0), part(mix, 1), part(mix, 2) });
        const auto mixed = [&](int size, const std::array<spv::Id, 3> &at) {
            const spv::Id type = vector_of(size);
            spv::Id sum = spv::NoResult;
            for (int i = 0; i < 3; i++) {
                const spv::Id term = size == 1 ? b.createBinOp(spv::OpFMul, type, at[i], part(weights, i)) : b.createBinOp(spv::OpVectorTimesScalar, type, at[i], part(weights, i));
                sum = i == 0 ? term : b.createBinOp(spv::OpFAdd, type, sum, term);
            }
            return sum;
        };
        // and what is interpolated on the surface is so with the w of each corner
        const auto mixed_on_surface = [&](int size, const std::array<spv::Id, 3> &at) {
            const spv::Id type = vector_of(size);
            std::array<spv::Id, 3> scaled;
            for (int i = 0; i < 3; i++)
                scaled[i] = size == 1 ? b.createBinOp(spv::OpFMul, type, at[i], part(clip[i], 2)) : b.createBinOp(spv::OpVectorTimesScalar, type, at[i], part(clip[i], 2));
            return b.createBinOp(spv::OpFDiv, type, mixed(size, scaled), size == 1 ? w : splat(size, w));
        };
        const spv::Id depth_for_host = mixed(1, { part(host[0], 2), part(host[1], 2), part(host[2], 2) });
        // host_y also shrinks to the viewport of the host, and x shrinks as much. The host has no viewport that
        // mirrors: x is mirrored here for a negative width
        spv::Id host_x = b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { host_y });
        host_x = b.createTriOp(spv::OpSelect, f32, b.createBinOp(spv::OpFOrdLessThan, boolean, part(viewport_scale, 0), number(0.0f)), b.createUnaryOp(spv::OpFNegate, f32, host_x), host_x);
        const spv::Id made_host = b.createCompositeConstruct(v4, { b.createBinOp(spv::OpFMul, f32, part(for_host, 0), host_x), b.createBinOp(spv::OpFMul, f32, part(for_host, 1), host_y), depth_for_host, w });
        const spv::Id made_surface = b.createCompositeConstruct(v4, { part(snapped, 0), part(snapped, 1), w, part(surface[0], 3) });
        b.createStore(pick(4, is_made, made_host, of_triangle(4, host)), element(host_positions, corner));
        b.createStore(pick(4, is_made, made_surface, of_triangle(4, surface)), element(surface_positions, corner));
        for (size_t k = 0; k < passed.size(); k++) {
            const std::array<spv::Id, 3> at{ load_at(passed[k].first, 0), load_at(passed[k].first, 1), load_at(passed[k].first, 2) };
            spv::Id made = with_corners ? weighted(4, mix, at) : mixed(4, at);
            if (with_corners && (locations[k] == 1 || locations[k] == 2))
                made = keep_as_8_bits(b, glsl, made);
            b.createStore(pick(4, is_made, made, of_triangle(4, at)), element(values[k], corner));
        }
        if (window_depth) {
            const std::array<spv::Id, 3> at{ load_at(depth.first, 0), load_at(depth.first, 1), load_at(depth.first, 2) };
            b.createStore(pick(2, is_made, mixed_on_surface(2, at), of_triangle(2, at)), element(window_depths, corner));
        }
        if (with_depth) {
            // a negative depth tells that the draw keeps the depth of the host
            const std::array<spv::Id, 3> at{ part(load_at(vertex_depth, 0), 0), part(load_at(vertex_depth, 1), 0), part(load_at(vertex_depth, 2), 0) };
            const spv::Id made = pick(1, less(at[0], number(0.0f)), at[0], b.createBuiltinCall(f32, glsl, GLSLstd450FMax, { mixed_on_surface(1, at), number(0.0f) }));
            b.createStore(pick(1, is_made, made, of_triangle(1, at)), element(depths, corner));
        }
    });

    // The strip. A flat output of a triangle is that of one of its vertices: the first one for Vulkan, the last one
    // for OpenGL. A triangle that the order of a Vita turned over is turned back by starting the strip with its first
    // vertex twice
    const bool first_vertex_gives_flat = target == Target::SpirVVulkan;
    const spv::Id extra = b.createTriOp(spv::OpSelect, i32, load(turned), whole(1), whole(0));
    const spv::Id vertices = b.createTriOp(spv::OpSelect, i32, b.createBinOp(spv::OpSGreaterThanEqual, boolean, total, whole(3)), b.createBinOp(spv::OpIAdd, i32, total, extra), whole(0));
    const spv::Id safe_total = b.createBuiltinCall(i32, glsl, GLSLstd450SMax, { total, whole(3) });
    // the strip takes the corners 0, 1, n - 1, 2, n - 2, ...
    const auto corner_of_strip = [&](spv::Id at) {
        const spv::Id odd = b.createBinOp(spv::OpINotEqual, boolean, b.createBinOp(spv::OpBitwiseAnd, i32, at, whole(1)), whole(0));
        const spv::Id from_start = b.createBinOp(spv::OpSDiv, i32, b.createBinOp(spv::OpIAdd, i32, at, whole(1)), whole(2));
        const spv::Id from_end = b.createBinOp(spv::OpISub, i32, safe_total, b.createBinOp(spv::OpSDiv, i32, at, whole(2)));
        return b.createBinOp(spv::OpSMod, i32, b.createTriOp(spv::OpSelect, i32, odd, from_start, from_end), safe_total);
    };
    spv::Id bias = spv::NoResult;
    if (with_depth)
        bias = b.createBinOp(spv::OpISub, i32, b.createUnaryOp(spv::OpConvertFToS, i32, part(load_at(vertex_depth, 0), 1)), whole(1));
    for_each(vertices, [&](spv::Id vertex) {
        const spv::Id here = corner_of_strip(b.createBuiltinCall(i32, glsl, GLSLstd450SMax, { b.createBinOp(spv::OpISub, i32, vertex, extra), whole(0) }));
        b.createStore(load(element(host_positions, here)), utils::create_access_chain(b, spv::StorageClassOutput, gl_out, { whole(0) }));
        if (with_point_size)
            b.createStore(load(utils::create_access_chain(b, spv::StorageClassInput, gl_in, { whole(0), whole(1) })), utils::create_access_chain(b, spv::StorageClassOutput, gl_out, { whole(1) }));
        for (size_t k = 0; k < passed.size(); k++)
            b.createStore(load(element(values[k], here)), passed[k].second);
        if (window_depth)
            b.createStore(load(element(window_depths, here)), depth.second);
        // the triangle this vertex gives the flat outputs of
        spv::Id triangle = b.createBinOp(spv::OpISub, i32, first_vertex_gives_flat ? vertex : b.createBinOp(spv::OpISub, i32, vertex, whole(2)), extra);
        triangle = b.createBuiltinCall(i32, glsl, GLSLstd450SClamp, { triangle, whole(0), b.createBinOp(spv::OpISub, i32, safe_total, whole(3)) });
        std::array<spv::Id, 3> of_triangle;
        for (int i = 0; i < 3; i++)
            of_triangle[i] = corner_of_strip(b.createBinOp(spv::OpIAdd, i32, triangle, whole(i)));
        for (uint32_t k = 0; with_corners && k <= count; k++)
            for (int i = 0; i < 3; i++)
                b.createStore(load(element(k < count ? values[k] : surface_positions, of_triangle[i])), corners[3 * k + i]);
        if (with_depth) {
            const std::array<spv::Id, 3> depth_setup = create_vita_depth_setup(b, glsl, { load(element(surface_positions, of_triangle[0])), load(element(surface_positions, of_triangle[1])), load(element(surface_positions, of_triangle[2])) },
                { load(element(depths, of_triangle[0])), load(element(depths, of_triangle[1])), load(element(depths, of_triangle[2])) }, bias);
            for (int i = 0; i < 3; i++)
                b.createStore(depth_setup[i], depth_setup_vars[i]);
        }
        b.createNoResultOp(spv::OpEmitVertex);
    });
    b.createNoResultOp(spv::OpEndPrimitive);

    b.makeReturn(false);
    b.leaveFunction();
    auto *entry_point = b.addEntryPoint(spv::ExecutionModelGeometry, entry, "main_gs");
    for (const spv::Id id : interfaces)
        entry_point->addIdOperand(id);
    b.addExecutionMode(entry, spv::ExecutionModeTriangles);
    b.addExecutionMode(entry, spv::ExecutionModeOutputTriangleStrip);
    // seven corners, and the first one twice
    b.addExecutionMode(entry, spv::ExecutionModeOutputVertices, 8);
    b.addExecutionMode(entry, spv::ExecutionModeInvocations, 1);

    GeneratedShader shader;
    b.dump(shader.spirv);
    if (target == Target::GLSLOpenGL) {
        spirv_cross::CompilerGLSL glsl(std::move(shader.spirv));
        spirv_cross::CompilerGLSL::Options options;
#ifdef __ANDROID__
        options.version = 320;
        options.es = true;
#else
        options.version = 430;
        options.es = false;
        options.enable_420pack_extension = true;
#endif
        glsl.set_common_options(options);
        shader.glsl = glsl.compile();
        shader.spirv.clear();
    }
    return shader;
}

GeneratedShader create_vita_line_geometry_shader(const std::vector<uint32_t> &locations, bool with_corners, bool window_depth, Target target) {
    spv::SpvBuildLogger logger;
    spv::Builder b(spv::Spv_1_0, 0x1337 << 12, &logger);
    b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
    b.addCapability(spv::CapabilityGeometry);
    spv::Function *entry = b.makeEntryPoint("main_gs");
    spv::Id std_builtins = b.import("GLSL.std.450");

    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id boolean = b.makeBoolType();
    const spv::Id v2 = b.makeVectorType(f32, 2);
    const spv::Id v3 = b.makeVectorType(f32, 3);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id iv2 = b.makeVectorType(i32, 2);
    const spv::Id iv4 = b.makeVectorType(i32, 4);
    const spv::Id two = b.makeUintConstant(2);
    std::vector<spv::Id> interfaces;

    const spv::Id in_block = b.makeStructType({ v4 }, "gl_PerVertex");
    b.addDecoration(in_block, spv::DecorationBlock);
    b.addMemberName(in_block, 0, "gl_Position");
    b.addMemberDecoration(in_block, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
    const spv::Id gl_in = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeArrayType(in_block, two, 0), "gl_in");
    const spv::Id out_block = b.makeStructType({ v4 }, "gl_PerVertex_out");
    b.addDecoration(out_block, spv::DecorationBlock);
    b.addMemberName(out_block, 0, "gl_Position");
    b.addMemberDecoration(out_block, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
    const spv::Id gl_out = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, out_block, "");
    interfaces.push_back(gl_in);
    interfaces.push_back(gl_out);

    const auto make_var = [&](spv::StorageClass storage, spv::Id type, uint32_t location, const std::string &name, spv::Decoration interpolation = spv::DecorationMax) {
        const spv::Id var = b.createVariable(spv::NoPrecision, storage, type, name.c_str());
        b.addDecoration(var, spv::DecorationLocation, location);
        if (interpolation != spv::DecorationMax)
            b.addDecoration(var, interpolation);
        interfaces.push_back(var);
        return var;
    };
    std::vector<std::pair<spv::Id, spv::Id>> passed;
    for (const uint32_t location : locations)
        passed.emplace_back(make_var(spv::StorageClassInput, b.makeArrayType(v4, two, 0), location, fmt::format("in{}", location)),
            make_var(spv::StorageClassOutput, v4, location, fmt::format("out{}", location)));
    std::pair<spv::Id, spv::Id> depth{ spv::NoResult, spv::NoResult };
    if (window_depth)
        depth = { make_var(spv::StorageClassInput, b.makeArrayType(v2, two, 0), 15, "in_depth", spv::DecorationNoPerspective),
            make_var(spv::StorageClassOutput, v2, 15, "out_depth", spv::DecorationNoPerspective) };
    const spv::Id position = make_var(spv::StorageClassInput, b.makeArrayType(v4, two, 0), VITA_POSITION_LOCATION, "vita_position");
    const spv::Id line = make_var(spv::StorageClassOutput, iv4, VITA_LINE_LOCATION, "vita_line", spv::DecorationFlat);
    // the values of the inputs at the corners of the triangle a Vita interpolates them over, then its corners
    const uint32_t corner_count = with_corners ? static_cast<uint32_t>(locations.size()) : 0;
    std::vector<spv::Id> corners;
    for (uint32_t k = 0; with_corners && k <= corner_count; k++)
        for (uint32_t i = 0; i < 3; i++)
            corners.push_back(make_var(spv::StorageClassOutput, v4, VITA_LINE_CORNERS_BASE_LOCATION + 3 * k + i, k < corner_count ? fmt::format("vita_value{}_{}", k, i) : fmt::format("vita_corner{}", i), spv::DecorationFlat));
    const spv::Id clip_in = make_var(spv::StorageClassInput, b.makeArrayType(v4, two, 0), VITA_CLIP_LOCATION, "vita_clip");
    const spv::Id viewport_in = make_var(spv::StorageClassInput, b.makeArrayType(v4, two, 0), VITA_VIEWPORT_LOCATION, "vita_viewport");

    const auto load_at = [&](spv::Id array, int index) {
        return b.createLoad(utils::create_access_chain(b, spv::StorageClassInput, array, { b.makeIntConstant(index) }), spv::NoPrecision);
    };
    const auto fop = [&](spv::Op op, spv::Id type, spv::Id a, spv::Id c) { return b.createBinOp(op, type, a, c); };
    const auto x = [&](spv::Id v) { return b.createCompositeExtract(v, f32, 0); };
    const auto y = [&](spv::Id v) { return b.createCompositeExtract(v, f32, 1); };
    const auto part = [&](spv::Id v, int i) { return b.createCompositeExtract(v, f32, i); };
    const auto number = [&](float value) { return b.makeFloatConstant(value); };
    const auto local = [&](spv::Id type, const char *name) { return b.createVariable(spv::NoPrecision, spv::StorageClassFunction, type, name); };
    const auto load = [&](spv::Id var) { return b.createLoad(var, spv::NoPrecision); };
    const auto both = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalAnd, boolean, p, q); };
    const auto either = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalOr, boolean, p, q); };
    const auto no = [&](spv::Id p) { return b.createUnaryOp(spv::OpLogicalNot, boolean, p); };
    const auto less = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpFOrdLessThan, boolean, p, q); };
    const auto same = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpFOrdEqual, boolean, p, q); };
    const auto vector_of = [&](int size) { return size == 1 ? f32 : b.makeVectorType(f32, size); };
    const auto choose = [&](int size, spv::Id condition, spv::Id p, spv::Id q) {
        if (size > 1)
            condition = b.createCompositeConstruct(b.makeVectorType(boolean, size), std::vector<spv::Id>(size, condition));
        return b.createTriOp(spv::OpSelect, vector_of(size), condition, p, q);
    };
    const auto splat = [&](int size, spv::Id value) { return b.createCompositeConstruct(vector_of(size), std::vector<spv::Id>(size, value)); };
    const auto negated = [&](spv::Id value) { return b.createUnaryOp(spv::OpFNegate, b.getTypeId(value), value); };
    VitaClipArithmetic arithmetic;
    // 0, from what a driver cannot tell is not under it: the number of the primitive (see VitaClipArithmetic)
    const spv::Id primitive = b.createVariable(spv::NoPrecision, spv::StorageClassInput, i32, "gl_PrimitiveIDIn");
    b.addDecoration(primitive, spv::DecorationBuiltIn, spv::BuiltInPrimitiveId);
    interfaces.push_back(primitive);
    arithmetic.zero = b.createUnaryOp(spv::OpBitcast, u32, b.createBuiltinCall(i32, std_builtins, GLSLstd450SMin, { b.makeIntConstant(0), b.createLoad(primitive, spv::NoPrecision) }));
    const auto times = [&](spv::Id p, spv::Id q) { return create_vita_clip_multiply(b, arithmetic, p, q); };
    const auto plus = [&](spv::Id p, spv::Id q) { return create_vita_clip_add(b, std_builtins, arithmetic, p, q); };
    // what the two ends have (vectors of size floats), each times its weight, added up as the clipper does
    const auto weighted = [&](int size, spv::Id mix, spv::Id at0, spv::Id at1) {
        if (size == 1) {
            const spv::Id terms = times(mix, b.createCompositeConstruct(v2, { at0, at1 }));
            return plus(part(terms, 0), part(terms, 1));
        }
        return plus(times(splat(size, part(mix, 0)), at0), times(splat(size, part(mix, 1)), at1));
    };

    // the ends as given: where the vertex program left them in clip space (x, y and w), on the surface and for the host
    spv::Id given[2], given_surface[2], given_host[2];
    for (int i = 0; i < 2; i++) {
        const spv::Id at = load_at(clip_in, i);
        given_surface[i] = load_at(position, i);
        given_host[i] = b.createLoad(utils::create_access_chain(b, spv::StorageClassInput, gl_in, { b.makeIntConstant(i), b.makeIntConstant(0) }), spv::NoPrecision);
        given[i] = b.createCompositeConstruct(v3, { part(at, 0), part(at, 1), part(given_surface[i], 2) });
    }
    const spv::Id units = part(load_at(clip_in, 0), 2), host_y = part(load_at(clip_in, 0), 3);
    const spv::Id viewport = load_at(viewport_in, 0);
    const spv::Id viewport_scale = b.createCompositeConstruct(v2, { part(viewport, 0), part(viewport, 1) });
    const spv::Id viewport_offset = b.createCompositeConstruct(v2, { part(viewport, 2), part(viewport, 3) });

    // A Vita clips a line to its guard band as it does a triangle (see create_vita_iterator_geometry_shader), and
    // picks the pixels of what is left: of the line between the ends the clip made, snapped as any vertex is, from
    // the end that the order of the clipper puts first: the one nearer the middle up or down in clip space. Each end
    // is kept as how much of each end of the line given it is, then which one it is: 0 for an end given, and 4 for
    // one made at the top of the band, 5 at the bottom, 6 at the left and 7 at the right. Measured on a Vita through
    // the pixels of lines that leave the band (render_line_clip of VitaAutotests).
    const spv::Id mixes[2] = { local(v3, "vita_clip_mix0"), local(v3, "vita_clip_mix1") };
    const spv::Id kept = local(boolean, "vita_clip_kept");
    // whether the order a Vita takes the ends in is the other way around
    const spv::Id turned = local(boolean, "vita_clip_turned");
    b.createStore(b.makeBoolConstant(false), turned);
    b.createStore(b.makeCompositeConstant(v3, { number(1.0f), number(0.0f), number(0.0f) }), mixes[0]);
    b.createStore(b.makeCompositeConstant(v3, { number(0.0f), number(1.0f), number(0.0f) }), mixes[1]);
    b.createStore(b.makeBoolConstant(true), kept);
    // a line well within the band is not looked at further
    spv::Id near_band = b.makeBoolConstant(false);
    for (int i = 0; i < 2; i++) {
        const spv::Id reach = b.createBinOp(spv::OpFMul, f32, part(given[i], 2), number(1.499f));
        const spv::Id within = both(b.createBinOp(spv::OpFOrdLessThanEqual, boolean, b.createBuiltinCall(f32, std_builtins, GLSLstd450FAbs, { part(given[i], 0) }), reach),
            b.createBinOp(spv::OpFOrdLessThanEqual, boolean, b.createBuiltinCall(f32, std_builtins, GLSLstd450FAbs, { part(given[i], 1) }), reach));
        near_band = either(near_band, no(within));
    }
    near_band = both(near_band, b.createBinOp(spv::OpFUnordNotEqual, boolean, host_y, number(0.0f)));
    {
        spv::Builder::If may_clip(near_band, spv::SelectionControlMaskNone, b);
        const spv::Id x2 = b.createCompositeConstruct(v2, { part(given[0], 0), part(given[1], 0) });
        const spv::Id y2 = b.createCompositeConstruct(v2, { part(given[0], 1), part(given[1], 1) });
        const spv::Id w2 = b.createCompositeConstruct(v2, { part(given[0], 2), part(given[1], 2) });
        // how far inside of each side of the band each end is
        const spv::Id reach = times(splat(2, number(1.5f)), w2);
        const spv::Id from_top = plus(reach, negated(y2)), from_bottom = plus(reach, y2), from_left = plus(reach, x2), from_right = plus(reach, negated(x2));
        const auto reaches_out = [&](spv::Id distances) {
            return b.createUnaryOp(spv::OpAny, boolean, b.createBinOp(spv::OpFOrdLessThan, b.makeVectorType(boolean, 2), distances, splat(2, number(0.0f))));
        };
        const spv::Id over_top = reaches_out(from_top), beyond_right = reaches_out(from_right);
        // a line that is cut starts at the end nearer the middle up or down; of two as far, at the one above the
        // middle; of two at the same height, at the one nearer the middle across
        {
            const auto away = [&](int n) { return b.createBuiltinCall(f32, std_builtins, GLSLstd450FAbs, { part(given[n], 1) }); };
            const auto across = [&](int n) { return b.createBuiltinCall(f32, std_builtins, GLSLstd450FAbs, { part(given[n], 0) }); };
            const spv::Id above = less(part(given[0], 1), part(given[1], 1));
            const spv::Id level = same(part(given[0], 1), part(given[1], 1));
            const spv::Id second_first = either(less(away(1), away(0)), both(same(away(1), away(0)), either(above, both(level, less(across(1), across(0))))));
            const spv::Id clips = either(either(over_top, beyond_right), either(reaches_out(from_bottom), reaches_out(from_left)));
            b.createStore(both(clips, second_first), turned);
        }
        // the four cuts, in the order of those of a triangle
        for (int pass = 0; pass < 4; pass++) {
            const spv::Id first_of_two = (pass & 1) ? beyond_right : over_top;
            const spv::Id chosen = pass == 0 ? from_top : (pass == 1 ? from_right : (pass == 2 ? from_bottom : from_left));
            const spv::Id other = pass == 0 ? from_bottom : (pass == 1 ? from_left : (pass == 2 ? from_top : from_right));
            const float chosen_side = pass == 0 ? 4.0f : (pass == 1 ? 7.0f : (pass == 2 ? 5.0f : 6.0f));
            const float other_side = pass == 0 ? 5.0f : (pass == 1 ? 6.0f : (pass == 2 ? 4.0f : 7.0f));
            const spv::Id distances = choose(2, first_of_two, chosen, other);
            const spv::Id side = choose(1, first_of_two, number(chosen_side), number(other_side));
            const spv::Id end_a = load(mixes[0]), end_c = load(mixes[1]);
            const spv::Id mix_a = b.createCompositeConstruct(v2, { part(end_a, 0), part(end_a, 1) }), mix_c = b.createCompositeConstruct(v2, { part(end_c, 0), part(end_c, 1) });
            const spv::Id inside_a = weighted(1, mix_a, part(distances, 0), part(distances, 1)), inside_c = weighted(1, mix_c, part(distances, 0), part(distances, 1));
            const spv::Id a_in = b.createBinOp(spv::OpFOrdGreaterThanEqual, boolean, inside_a, number(0.0f));
            const spv::Id c_in = b.createBinOp(spv::OpFOrdGreaterThanEqual, boolean, inside_c, number(0.0f));
            const spv::Id crossing = b.createBinOp(spv::OpLogicalNotEqual, boolean, a_in, c_in);
            const spv::Id inner = choose(1, a_in, inside_a, inside_c), outer = negated(choose(1, a_in, inside_c, inside_a));
            const spv::Id mix_in = choose(2, a_in, mix_a, mix_c), mix_out = choose(2, a_in, mix_c, mix_a);
            const spv::Id reciprocal = create_vita_clip_reciprocal(b, arithmetic, plus(inner, outer));
            const spv::Id made = times(plus(times(splat(2, inner), mix_out), times(splat(2, outer), mix_in)), splat(2, reciprocal));
            const spv::Id end_made = b.createCompositeConstruct(v3, { part(made, 0), part(made, 1), side });
            b.createStore(choose(3, both(crossing, c_in), end_made, end_a), mixes[0]);
            b.createStore(choose(3, both(crossing, a_in), end_made, end_c), mixes[1]);
            // nothing is left of a line with both ends beyond a side
            b.createStore(both(load(kept), either(a_in, c_in)), kept);
        }
        may_clip.makeEndIf();
    }

    // what each end has: for the host (clip), on the surface, and the inputs of the fragment shader
    spv::Id clip[2], surface[2];
    std::vector<std::array<spv::Id, 2>> values(passed.size());
    spv::Id window_depths[2] = { spv::NoResult, spv::NoResult };
    for (int i = 0; i < 2; i++) {
        const spv::Id end = load(mixes[i]);
        const spv::Id mix = b.createCompositeConstruct(v2, { part(end, 0), part(end, 1) });
        const spv::Id which = part(end, 2);
        const spv::Id is_made = less(number(2.5f), which);
        // in clip space, where the coordinate the end was cut at is on the band
        const spv::Id cut = weighted(3, mix, given[0], given[1]);
        const spv::Id w = part(cut, 2);
        const spv::Id reach = times(number(1.5f), w);
        const auto within = [&](spv::Id value) {
            return b.createBuiltinCall(f32, std_builtins, GLSLstd450FMin, { b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { value, negated(reach) }), reach });
        };
        const spv::Id cut_x = choose(1, same(which, number(6.0f)), negated(reach), choose(1, same(which, number(7.0f)), reach, within(part(cut, 0))));
        const spv::Id cut_y = choose(1, same(which, number(4.0f)), reach, choose(1, same(which, number(5.0f)), negated(reach), within(part(cut, 1))));
        // through the viewport to the surface, snapped, and back for the host, as the vertex shader does
        const spv::Id units_v2 = splat(2, units);
        spv::Id on_surface = b.createBinOp(spv::OpFDiv, v2, b.createCompositeConstruct(v2, { cut_x, cut_y }), splat(2, w));
        on_surface = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpFMul, v2, on_surface, viewport_scale), viewport_offset);
        on_surface = b.createBinOp(spv::OpFDiv, v2, on_surface, units_v2);
        on_surface = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpVectorTimesScalar, v2, on_surface, number(16.0f)), splat(2, number(0.5f)));
        const spv::Id snapped = b.createBinOp(spv::OpFDiv, v2, b.createBuiltinCall(v2, std_builtins, GLSLstd450Floor, { on_surface }), splat(2, number(16.0f)));
        spv::Id for_host = b.createBinOp(spv::OpFSub, v2, b.createBinOp(spv::OpFMul, v2, snapped, units_v2), viewport_offset);
        for_host = b.createBinOp(spv::OpVectorTimesScalar, v2, b.createBinOp(spv::OpFDiv, v2, for_host, viewport_scale), w);
        // the rest is what the host interpolates, which it does in clip space
        const auto mixed = [&](int size, spv::Id at0, spv::Id at1) {
            const spv::Id type = vector_of(size);
            const spv::Op scale = size == 1 ? spv::OpFMul : spv::OpVectorTimesScalar;
            return b.createBinOp(spv::OpFAdd, type, b.createBinOp(scale, type, at0, part(mix, 0)), b.createBinOp(scale, type, at1, part(mix, 1)));
        };
        const spv::Id depth_for_host = mixed(1, part(given_host[0], 2), part(given_host[1], 2));
        // host_y also shrinks to the viewport of the host, and x shrinks as much, mirrored for a negative width
        spv::Id host_x = b.createBuiltinCall(f32, std_builtins, GLSLstd450FAbs, { host_y });
        host_x = b.createTriOp(spv::OpSelect, f32, less(part(viewport_scale, 0), number(0.0f)), negated(host_x), host_x);
        const spv::Id made_host = b.createCompositeConstruct(v4, { b.createBinOp(spv::OpFMul, f32, part(for_host, 0), host_x), b.createBinOp(spv::OpFMul, f32, part(for_host, 1), host_y), depth_for_host, w });
        const spv::Id made_surface = b.createCompositeConstruct(v4, { part(snapped, 0), part(snapped, 1), w, part(given_surface[0], 3) });
        clip[i] = choose(4, is_made, made_host, given_host[i]);
        surface[i] = choose(4, is_made, made_surface, given_surface[i]);
        for (size_t k = 0; k < passed.size(); k++) {
            const spv::Id at[2] = { load_at(passed[k].first, 0), load_at(passed[k].first, 1) };
            spv::Id made = weighted(4, mix, at[0], at[1]);
            if (locations[k] == 1 || locations[k] == 2)
                made = keep_as_8_bits(b, std_builtins, made);
            values[k][i] = choose(4, is_made, made, at[i]);
        }
        if (window_depth) {
            // what is interpolated on the surface is so with the w of each end
            const spv::Id at[2] = { load_at(depth.first, 0), load_at(depth.first, 1) };
            const spv::Id on_screen = b.createBinOp(spv::OpFDiv, v2, mixed(2, b.createBinOp(spv::OpVectorTimesScalar, v2, at[0], part(given[0], 2)), b.createBinOp(spv::OpVectorTimesScalar, v2, at[1], part(given[1], 2))), splat(2, w));
            window_depths[i] = choose(2, is_made, on_screen, at[i]);
        }
    }
    // the ends on the surface, in 16ths of a pixel, as the vertex shader snapped them
    spv::Id ends[2];
    for (int i = 0; i < 2; i++) {
        const spv::Id xy = b.createOp(spv::OpVectorShuffle, v2, { { true, surface[i] }, { true, surface[i] }, { false, 0 }, { false, 1 } });
        const spv::Id half = b.makeFloatConstant(0.5f);
        const spv::Id scaled = b.createBuiltinCall(v2, std_builtins, GLSLstd450Floor, { b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpVectorTimesScalar, v2, xy, b.makeFloatConstant(16.0f)), b.makeCompositeConstant(v2, { half, half })) });
        ends[i] = b.createUnaryOp(spv::OpConvertFToS, iv2, scaled);
    }
    const spv::Id d = fop(spv::OpFSub, v2,
        b.createOp(spv::OpVectorShuffle, v2, { { true, surface[1] }, { true, surface[1] }, { false, 0 }, { false, 1 } }),
        b.createOp(spv::OpVectorShuffle, v2, { { true, surface[0] }, { true, surface[0] }, { false, 0 }, { false, 1 } }));
    const spv::Id ad = b.createBuiltinCall(v2, std_builtins, GLSLstd450FAbs, { d });
    const spv::Id x_major = fop(spv::OpFOrdGreaterThanEqual, boolean, x(ad), y(ad));
    const spv::Id length = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { x(ad), y(ad) });
    // A Vita interpolates the inputs along a line as it does over a triangle (see interpolate_at_vita_corners), with
    // the same arithmetic: the triangle here is the start moved half a pixel either way along the minor axis, and
    // the end moved the second way. Measured on a Vita through the colors of render_line_clip of VitaAutotests, which
    // the arithmetic gives for every pixel, and which no rounding of the exact value along the line does. The other
    // triangles of these four corners give the same colors there.
    spv::Id triangle[3];
    {
        const spv::Id half = b.makeFloatConstant(0.5f);
        const spv::Id none = b.makeFloatConstant(0.0f);
        const spv::Id across = b.createTriOp(spv::OpSelect, v2, b.createCompositeConstruct(b.makeVectorType(boolean, 2), { x_major, x_major }),
            b.makeCompositeConstant(v2, { none, half }), b.makeCompositeConstant(v2, { half, none }));
        const auto corner = [&](int end, spv::Op way) {
            const spv::Id xy = fop(way, v2, b.createOp(spv::OpVectorShuffle, v2, { { true, surface[end] }, { true, surface[end] }, { false, 0 }, { false, 1 } }), across);
            return b.createCompositeConstruct(v4, { x(xy), y(xy), part(surface[end], 2), none });
        };
        triangle[0] = corner(0, spv::OpFSub);
        triangle[1] = corner(0, spv::OpFAdd);
        triangle[2] = corner(1, spv::OpFAdd);
    }
    // a line too far for the integers of the fragment shader is not tested there
    const spv::Id limit = b.makeFloatConstant(1 << 20);
    spv::Id reachable = b.makeBoolConstant(true);
    for (int i = 0; i < 2; i++) {
        const spv::Id far = b.createBuiltinCall(v2, std_builtins, GLSLstd450FAbs, { b.createOp(spv::OpVectorShuffle, v2, { { true, surface[i] }, { true, surface[i] }, { false, 0 }, { false, 1 } }) });
        reachable = fop(spv::OpLogicalAnd, boolean, reachable, fop(spv::OpFOrdLessThan, boolean, b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { x(far), y(far) }), limit));
    }
    const spv::Id zero = b.makeFloatConstant(0.0f);
    const spv::Id one = b.makeFloatConstant(1.0f);
    const spv::Id w0 = b.createCompositeExtract(clip[0], f32, 3), w1 = b.createCompositeExtract(clip[1], f32, 3);
    const spv::Id in_front[2] = { fop(spv::OpFOrdGreaterThan, boolean, w0, zero), fop(spv::OpFOrdGreaterThan, boolean, w1, zero) };
    // a line with no end in front of the eye has no pixels
    const spv::Id visible = both(load(kept), fop(spv::OpLogicalAnd, boolean, fop(spv::OpFOrdGreaterThan, boolean, length, zero), fop(spv::OpLogicalOr, boolean, in_front[0], in_front[1])));
    {
        spv::Builder::If draw(visible, spv::SelectionControlMaskNone, b);
        const auto pick = [&](spv::Id condition, spv::Id yes, spv::Id no) { return b.createTriOp(spv::OpSelect, f32, condition, yes, no); };
        // the fragment shader tests the pixels of a line it can reach with both ends in front of the eye. Another line
        // is drawn whole, as the host would: the part in front of the eye, as wide as the line
        const spv::Id tested = fop(spv::OpLogicalAnd, boolean, reachable, fop(spv::OpLogicalAnd, boolean, in_front[0], in_front[1]));
        const spv::Id as_given = b.createCompositeConstruct(iv4, { b.createCompositeExtract(ends[0], i32, 0), b.createCompositeExtract(ends[0], i32, 1), b.createCompositeExtract(ends[1], i32, 0), b.createCompositeExtract(ends[1], i32, 1) });
        const spv::Id other_way = b.createOp(spv::OpVectorShuffle, iv4, { { true, as_given }, { true, as_given }, { false, 2 }, { false, 3 }, { false, 0 }, { false, 1 } });
        const spv::Id is_turned = load(turned);
        const spv::Id ends_value = b.createTriOp(spv::OpSelect, iv4, b.createCompositeConstruct(b.makeVectorType(boolean, 4), { is_turned, is_turned, is_turned, is_turned }), other_way, as_given);
        const spv::Id whole = b.makeCompositeConstant(iv4, { b.makeIntConstant(std::numeric_limits<int32_t>::min()), b.makeIntConstant(0), b.makeIntConstant(0), b.makeIntConstant(0) });
        const spv::Id tested4 = b.createCompositeConstruct(b.makeVectorType(boolean, 4), { tested, tested, tested, tested });
        const spv::Id line_value = b.createTriOp(spv::OpSelect, iv4, tested4, ends_value, whole);

        // how far the quad of a tested line goes on either side of it, in normalized device coordinates: half its
        // width and a pixel and a half
        const spv::Id margin = b.createBuiltinCall(v2, std_builtins, GLSLstd450UnpackHalf2x16, { b.createUnaryOp(spv::OpBitcast, u32, b.createCompositeExtract(surface[0], f32, 3)) });
        // the quad of a line drawn whole only has the half width. The ends tell the size of a pixel along the major
        // axis, so how much of the margin the pixel and a half are: one map takes both ends to the surface, also
        // an end behind the eye
        spv::Id ndc[2];
        for (int i = 0; i < 2; i++) {
            const spv::Id w = b.createCompositeExtract(clip[i], f32, 3);
            ndc[i] = b.createBinOp(spv::OpFDiv, v2, b.createOp(spv::OpVectorShuffle, v2, { { true, clip[i] }, { true, clip[i] }, { false, 0 }, { false, 1 } }), b.createCompositeConstruct(v2, { w, w }));
        }
        const spv::Id ndc_length = b.createBuiltinCall(v2, std_builtins, GLSLstd450FAbs, { fop(spv::OpFSub, v2, ndc[1], ndc[0]) });
        const spv::Id padding = fop(spv::OpFDiv, f32, fop(spv::OpFMul, f32, b.makeFloatConstant(1.5f), pick(x_major, x(ndc_length), y(ndc_length))),
            fop(spv::OpFMul, f32, pick(x_major, x(margin), y(margin)), length));
        const spv::Id width_share = fop(spv::OpFSub, f32, one, b.createBuiltinCall(f32, std_builtins, GLSLstd450NClamp, { padding, zero, one }));
        spv::Id side = b.createTriOp(spv::OpSelect, v2, b.createCompositeConstruct(b.makeVectorType(boolean, 2), { x_major, x_major }),
            b.createCompositeConstruct(v2, { zero, y(margin) }), b.createCompositeConstruct(v2, { x(margin), zero }));
        side = b.createBinOp(spv::OpVectorTimesScalar, v2, side, pick(tested, one, width_share));

        // The quad of a tested line goes a pixel and a half past its ends on the screen. A point at s between the ends
        // on the screen is at t = s * w0 / (w1 - s * (w1 - w0)) between them in clip space, which is s when both ends
        // have the same w. The point may be past where the line vanishes, then the quad stops short of it.
        const spv::Id past = fop(spv::OpFDiv, f32, b.makeFloatConstant(1.5f), length);
        const spv::Id dw = fop(spv::OpFSub, f32, w1, w0);
        const auto to_clip_parameter = [&](spv::Id s, spv::Id least) {
            spv::Id denominator = fop(spv::OpFSub, f32, w1, fop(spv::OpFMul, f32, s, dw));
            denominator = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { denominator, fop(spv::OpFMul, f32, least, b.makeFloatConstant(1.0f / 64.0f)) });
            return fop(spv::OpFDiv, f32, fop(spv::OpFMul, f32, s, w0), denominator);
        };
        // The quad of a line drawn whole goes from end to end, or from where its w is small when the end is behind
        // the eye: the host clips it from there.
        const spv::Id w_near = fop(spv::OpFMul, f32, b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { w0, w1 }), b.makeFloatConstant(1.0f / 4096.0f));
        const spv::Id t_near = fop(spv::OpFDiv, f32, fop(spv::OpFSub, f32, w_near, w0), dw);
        const spv::Id along[2] = {
            pick(tested, to_clip_parameter(b.createUnaryOp(spv::OpFNegate, f32, past), w1), pick(in_front[0], zero, t_near)),
            pick(tested, to_clip_parameter(fop(spv::OpFAdd, f32, one, past), w0), pick(in_front[1], one, t_near)),
        };
        for (int end = 0; end < 2; end++) {
            const spv::Id t = along[end];
            const spv::Id at = b.createBuiltinCall(v4, std_builtins, GLSLstd450FMix, { clip[0], clip[1], b.createCompositeConstruct(v4, { t, t, t, t }) });
            const spv::Id w = b.createCompositeExtract(at, f32, 3);
            const spv::Id offset = b.createBinOp(spv::OpVectorTimesScalar, v2, side, w);
            const spv::Id at_xy = b.createOp(spv::OpVectorShuffle, v2, { { true, at }, { true, at }, { false, 0 }, { false, 1 } });
            for (int s = 0; s < 2; s++) {
                const spv::Id xy = fop(s == 0 ? spv::OpFSub : spv::OpFAdd, v2, at_xy, offset);
                const spv::Id corner = b.createCompositeConstruct(v4, { x(xy), y(xy), b.createCompositeExtract(at, f32, 2), w });
                b.createStore(corner, utils::create_access_chain(b, spv::StorageClassOutput, gl_out, { b.makeIntConstant(0) }));
                for (size_t k = 0; k < passed.size(); k++)
                    b.createStore(b.createBuiltinCall(v4, std_builtins, GLSLstd450FMix, { values[k][0], values[k][1], b.createCompositeConstruct(v4, { t, t, t, t }) }), passed[k].second);
                if (window_depth) {
                    // the depth is interpolated across the screen, not with w: the parameter along the line on the screen.
                    // The w of a corner is above 0, the test only keeps the depth finite if it rounds to 0.
                    const spv::Id divides = fop(spv::OpFOrdGreaterThan, boolean, w, b.makeFloatConstant(std::numeric_limits<float>::min()));
                    const spv::Id s = pick(divides, fop(spv::OpFDiv, f32, fop(spv::OpFMul, f32, t, w1), w), t);
                    b.createStore(b.createBuiltinCall(v2, std_builtins, GLSLstd450FMix, { window_depths[0], window_depths[1], b.createCompositeConstruct(v2, { s, s }) }), depth.second);
                }
                b.createStore(line_value, line);
                for (uint32_t k = 0; with_corners && k <= corner_count; k++)
                    for (int i = 0; i < 3; i++)
                        b.createStore(k < corner_count ? values[k][i / 2] : triangle[i], corners[3 * k + i]);
                b.createNoResultOp(spv::OpEmitVertex);
            }
        }
        b.createNoResultOp(spv::OpEndPrimitive);
        draw.makeEndIf();
    }

    b.makeReturn(false);
    b.leaveFunction();
    auto *entry_point = b.addEntryPoint(spv::ExecutionModelGeometry, entry, "main_gs");
    for (const spv::Id id : interfaces)
        entry_point->addIdOperand(id);
    b.addExecutionMode(entry, spv::ExecutionModeInputLines);
    b.addExecutionMode(entry, spv::ExecutionModeOutputTriangleStrip);
    b.addExecutionMode(entry, spv::ExecutionModeOutputVertices, 4);
    b.addExecutionMode(entry, spv::ExecutionModeInvocations, 1);

    GeneratedShader shader;
    b.dump(shader.spirv);
    if (target == Target::GLSLOpenGL) {
        spirv_cross::CompilerGLSL glsl(std::move(shader.spirv));
        spirv_cross::CompilerGLSL::Options options;
#ifdef __ANDROID__
        options.version = 320;
        options.es = true;
#else
        options.version = 430;
        options.es = false;
        options.enable_420pack_extension = true;
#endif
        glsl.set_common_options(options);
        shader.glsl = glsl.compile();
        shader.spirv.clear();
    }
    return shader;
}

usse::SpirvCode create_mask_test_shader() {
    spv::SpvBuildLogger logger;
    spv::Builder b(spv::Spv_1_0, 0x1337 << 12, &logger);
    b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
    b.addCapability(spv::CapabilityShader);
    spv::Function *entry = b.makeEntryPoint("main_fs");
    b.addExecutionMode(entry, spv::ExecutionModeOriginUpperLeft);

    TranslationState state;
    state.frag_coord_id = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeVectorType(b.makeFloatType(32), 4), "gl_FragCoord");
    b.addDecoration(state.frag_coord_id, spv::DecorationBuiltIn, spv::BuiltInFragCoord);
    state.mask_id = create_builtin_sampler(b, FeatureState{}, state, "f_mask");
    b.addDecoration(state.mask_id, spv::DecorationBinding, 1);
    b.addDecoration(state.mask_id, spv::DecorationDescriptorSet, 1);
    discard_masked_fragments(b, state);
    b.makeReturn(false);
    b.leaveFunction();
    b.addEntryPoint(spv::ExecutionModelFragment, entry, "main_fs")->addIdOperand(state.frag_coord_id);

    usse::SpirvCode code;
    b.dump(code);
    return code;
}

usse::SpirvCode create_vita_depth_fragment_shader(bool mask_test) {
    spv::SpvBuildLogger logger;
    spv::Builder b(spv::Spv_1_0, 0x1337 << 12, &logger);
    b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
    b.addCapability(spv::CapabilityShader);
    b.addCapability(spv::CapabilityInt64);
    const spv::Id glsl = b.import("GLSL.std.450");
    spv::Function *entry = b.makeEntryPoint("main_fs");
    b.addExecutionMode(entry, spv::ExecutionModeOriginUpperLeft);
    b.addExecutionMode(entry, spv::ExecutionModeDepthReplacing);

    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id iv4 = b.makeVectorType(b.makeIntType(32), 4);
    std::vector<spv::Id> interfaces;
    TranslationState state;
    state.frag_coord_id = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeVectorType(f32, 4), "gl_FragCoord");
    b.addDecoration(state.frag_coord_id, spv::DecorationBuiltIn, spv::BuiltInFragCoord);
    interfaces.push_back(state.frag_coord_id);
    std::array<spv::Id, 3> setup_vars;
    for (uint32_t i = 0; i < 3; i++) {
        setup_vars[i] = b.createVariable(spv::NoPrecision, spv::StorageClassInput, iv4, fmt::format("vita_depth{}", i).c_str());
        b.addDecoration(setup_vars[i], spv::DecorationLocation, VITA_DEPTH_LOCATIONS[i]);
        b.addDecoration(setup_vars[i], spv::DecorationFlat);
        interfaces.push_back(setup_vars[i]);
    }
    const spv::Id frag_depth = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, f32, "gl_FragDepth");
    b.addDecoration(frag_depth, spv::DecorationBuiltIn, spv::BuiltInFragDepth);
    interfaces.push_back(frag_depth);
    if (mask_test) {
        state.mask_id = create_builtin_sampler(b, FeatureState{}, state, "f_mask");
        b.addDecoration(state.mask_id, spv::DecorationBinding, 1);
        b.addDecoration(state.mask_id, spv::DecorationDescriptorSet, 1);
        discard_masked_fragments(b, state);
    }

    const spv::Id frag_coord = b.createLoad(state.frag_coord_id, spv::NoPrecision);
    std::array<spv::Id, 3> setup;
    for (int i = 0; i < 3; i++)
        setup[i] = b.createLoad(setup_vars[i], spv::NoPrecision);
    const spv::Id pixel = b.createUnaryOp(spv::OpConvertFToS, b.makeVectorType(b.makeIntType(32), 2), b.createOp(spv::OpVectorShuffle, b.makeVectorType(f32, 2), { { true, frag_coord }, { true, frag_coord }, { false, 0 }, { false, 1 } }));
    spv::Id valid = spv::NoResult;
    const spv::Id vita_depth = create_vita_depth(b, glsl, setup, pixel, valid);
    b.createStore(b.createTriOp(spv::OpSelect, f32, valid, vita_depth, b.createCompositeExtract(frag_coord, f32, 2)), frag_depth);
    b.makeReturn(false);
    b.leaveFunction();
    spv::Instruction *entry_point = b.addEntryPoint(spv::ExecutionModelFragment, entry, "main_fs");
    for (const spv::Id id : interfaces)
        entry_point->addIdOperand(id);

    usse::SpirvCode code;
    b.dump(code);
    return code;
}

usse::SpirvCode create_visibility_reduce_shader() {
    spv::SpvBuildLogger logger;
    spv::Builder b(spv::Spv_1_0, 0x1337 << 12, &logger);
    b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
    b.addCapability(spv::CapabilityShader);

    const auto uint_type = b.makeUintType(32);
    const auto zero = b.makeUintConstant(0);
    const auto one = b.makeUintConstant(1);
    const auto words_type = b.makeRuntimeArray(uint_type);
    b.addDecoration(words_type, spv::DecorationArrayStride, sizeof(uint32_t));
    const auto results_type = b.makeStructType({ words_type }, "VisibilityResults");
    b.addDecoration(results_type, spv::DecorationBufferBlock);
    b.addMemberDecoration(results_type, 0, spv::DecorationOffset, 0);
    const auto results = b.createVariable(spv::NoPrecision, spv::StorageClassUniform, results_type, "results");
    b.addDecoration(results, spv::DecorationDescriptorSet, 0);
    b.addDecoration(results, spv::DecorationBinding, 0);

    const auto parameters_type = b.makeStructType({ uint_type, uint_type }, "VisibilityParameters");
    b.addDecoration(parameters_type, spv::DecorationBlock);
    b.addMemberDecoration(parameters_type, 0, spv::DecorationOffset, 0);
    b.addMemberDecoration(parameters_type, 1, spv::DecorationOffset, sizeof(uint32_t));
    const auto parameters = b.createVariable(spv::NoPrecision, spv::StorageClassPushConstant, parameters_type, "parameters");
    const auto invocation = b.createVariable(spv::NoPrecision, spv::StorageClassInput, b.makeVectorType(uint_type, 3), "invocation");
    b.addDecoration(invocation, spv::DecorationBuiltIn, spv::BuiltInGlobalInvocationId);

    auto *entry = b.makeEntryPoint("main");
    b.addExecutionMode(entry, spv::ExecutionModeLocalSize, 64, 1, 1);
    const auto iterator = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, uint_type, "i");
    const auto result = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, uint_type, "result");
    const auto group = b.createCompositeExtract(b.createLoad(invocation, spv::NoPrecision), uint_type, 0);
    const auto group_count = b.createLoad(utils::create_access_chain(b, spv::StorageClassPushConstant, parameters, { one }), spv::NoPrecision);
    spv::Builder::If active_group(b.createBinOp(spv::OpULessThan, b.makeBoolType(), group, group_count), spv::SelectionControlMaskNone, b);

    const auto word_pointer = [&](spv::Id index) {
        return utils::create_access_chain(b, spv::StorageClassUniform, results, { zero, index });
    };
    const auto load_word = [&](spv::Id index) {
        return b.createLoad(word_pointer(index), spv::NoPrecision);
    };
    const auto headers_offset = b.createLoad(utils::create_access_chain(b, spv::StorageClassPushConstant, parameters, { zero }), spv::NoPrecision);
    const auto header = b.createBinOp(spv::OpIAdd, uint_type, headers_offset, b.createBinOp(spv::OpIMul, uint_type, group, b.makeUintConstant(4)));
    const auto first = load_word(header);
    const auto count = load_word(b.createBinOp(spv::OpIAdd, uint_type, header, one));
    b.createStore(load_word(b.createBinOp(spv::OpIAdd, uint_type, header, b.makeUintConstant(2))), result);

    auto loop = b.makeNewLoop();
    b.createStore(zero, iterator);
    b.createBranch(true, &loop.head);
    b.setBuildPoint(&loop.head);
    const auto i = b.createLoad(iterator, spv::NoPrecision);
    const auto has_query = b.createBinOp(spv::OpULessThan, b.makeBoolType(), i, count);
    b.createLoopMerge(&loop.merge, &loop.continue_target, spv::LoopControlMaskNone, {});
    b.createConditionalBranch(has_query, &loop.body, &loop.merge);
    b.setBuildPoint(&loop.body);
    const auto index = b.createBinOp(spv::OpIMul, uint_type, b.createBinOp(spv::OpIAdd, uint_type, first, i), b.makeUintConstant(2));
    const auto samples = load_word(index);
    const auto increment = b.createBinOp(spv::OpINotEqual, b.makeBoolType(), load_word(b.createBinOp(spv::OpIAdd, uint_type, index, one)), zero);
    const auto previous = b.createLoad(result, spv::NoPrecision);
    const auto accumulated = b.createBinOp(spv::OpIAdd, uint_type, previous, samples);
    const auto visible = b.createBinOp(spv::OpINotEqual, b.makeBoolType(), samples, zero);
    const auto boolean_result = b.createTriOp(spv::OpSelect, uint_type, visible, one, previous);
    b.createStore(b.createTriOp(spv::OpSelect, uint_type, increment, accumulated, boolean_result), result);
    b.createBranch(true, &loop.continue_target);
    b.setBuildPoint(&loop.continue_target);
    b.createStore(b.createBinOp(spv::OpIAdd, uint_type, i, one), iterator);
    b.createBranch(true, &loop.head);
    b.setBuildPoint(&loop.merge);
    b.closeLoop();

    b.createStore(b.createLoad(result, spv::NoPrecision), word_pointer(b.createBinOp(spv::OpIAdd, uint_type, header, b.makeUintConstant(3))));
    active_group.makeEndIf();
    b.makeReturn(false);
    b.leaveFunction();
    b.addEntryPoint(spv::ExecutionModelGLCompute, entry, "main")->addIdOperand(invocation);

    usse::SpirvCode code;
    b.dump(code);
    return code;
}

// Blend the color of the fragment with the color of the surface as a Vita does with blend
static spv::Id make_shader_blend(spv::Builder &b, utils::SpirvUtilFunctions &utils, spv::Id src, spv::Id dst, const SceGxmBlendInfo &blend, SceGxmColorBaseFormat base_format, spv::Id is_srgb) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v4 = b.makeVectorType(f32, 4);
    const spv::Id zero = b.makeFloatConstant(0.0f);
    const spv::Id one = b.makeFloatConstant(1.0f);

    switch (base_format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U16:
    case SCE_GXM_COLOR_BASE_FORMAT_U16U16: {
        // the fragment color is clamped to the range of a normalized surface before it is blended
        const spv::Id zeros = b.makeCompositeConstant(v4, { zero, zero, zero, zero });
        const spv::Id ones = b.makeCompositeConstant(v4, { one, one, one, one });
        src = b.createBuiltinCall(v4, utils.std_builtins, GLSLstd450FClamp, { src, zeros, ones });

        if (base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8 || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8
            || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8 || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8) {
            // the color is already an 8 bit value when the Vita blends it, the half precision of the fragment color must not decide the rounding
            const spv::Id scale = b.makeFloatConstant(255.0f);
            const spv::Id half = b.makeFloatConstant(0.5f);
            const spv::Id scales = b.makeCompositeConstant(v4, { scale, scale, scale, scale });
            const spv::Id halves = b.makeCompositeConstant(v4, { half, half, half, half });
            spv::Id scaled = b.createBinOp(spv::OpFMul, v4, src, scales);
            scaled = b.createBinOp(spv::OpFAdd, v4, scaled, halves);
            scaled = b.createBuiltinCall(v4, utils.std_builtins, GLSLstd450Floor, { scaled });
            src = b.createBinOp(spv::OpFDiv, v4, scaled, scales);
        }
        break;
    }
    default:
        break;
    }

    const auto component = [&](spv::Id vec, int index) {
        return b.createCompositeExtract(vec, f32, index);
    };
    const auto one_minus = [&](spv::Id value) {
        return b.createBinOp(spv::OpFSub, f32, one, value);
    };
    const auto min = [&](spv::Id lhs, spv::Id rhs) {
        return b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMin, { lhs, rhs });
    };

    const spv::Id src_alpha = component(src, 3);
    const spv::Id dst_alpha = component(dst, 3);

    const auto factor = [&](SceGxmBlendFactor blend_factor, int index) {
        switch (blend_factor) {
        case SCE_GXM_BLEND_FACTOR_ZERO: return zero;
        case SCE_GXM_BLEND_FACTOR_ONE: return one;
        case SCE_GXM_BLEND_FACTOR_SRC_COLOR: return component(src, index);
        case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return one_minus(component(src, index));
        case SCE_GXM_BLEND_FACTOR_SRC_ALPHA: return src_alpha;
        case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return one_minus(src_alpha);
        case SCE_GXM_BLEND_FACTOR_DST_COLOR: return component(dst, index);
        case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return one_minus(component(dst, index));
        case SCE_GXM_BLEND_FACTOR_DST_ALPHA: return dst_alpha;
        case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return one_minus(dst_alpha);
        case SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE: return index == 3 ? one : min(src_alpha, one_minus(dst_alpha));
        case SCE_GXM_BLEND_FACTOR_DST_ALPHA_SATURATE: return index == 3 ? one : min(dst_alpha, one_minus(src_alpha));
        }
        return one;
    };

    static constexpr SceGxmColorMask component_masks[4] = { SCE_GXM_COLOR_MASK_R, SCE_GXM_COLOR_MASK_G, SCE_GXM_COLOR_MASK_B, SCE_GXM_COLOR_MASK_A };
    std::vector<spv::Id> result(4);
    for (int i = 0; i < 4; i++) {
        const spv::Id s = component(src, i);
        const spv::Id d = component(dst, i);
        if (!(blend.colorMask & component_masks[i])) {
            // a component which is not written keeps the color of the surface
            result[i] = d;
            continue;
        }

        const SceGxmBlendFunc func = i == 3 ? blend.alphaFunc : blend.colorFunc;
        const SceGxmBlendFactor src_factor = i == 3 ? blend.alphaSrc : blend.colorSrc;
        const SceGxmBlendFactor dst_factor = i == 3 ? blend.alphaDst : blend.colorDst;
        const auto weighted_src = [&]() { return b.createBinOp(spv::OpFMul, f32, s, factor(src_factor, i)); };
        const auto weighted_dst = [&]() { return b.createBinOp(spv::OpFMul, f32, d, factor(dst_factor, i)); };
        switch (func) {
        case SCE_GXM_BLEND_FUNC_ADD:
            result[i] = b.createBinOp(spv::OpFAdd, f32, weighted_src(), weighted_dst());
            break;
        case SCE_GXM_BLEND_FUNC_SUBTRACT:
            result[i] = b.createBinOp(spv::OpFSub, f32, weighted_src(), weighted_dst());
            break;
        case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT:
            result[i] = b.createBinOp(spv::OpFSub, f32, weighted_dst(), weighted_src());
            break;
        case SCE_GXM_BLEND_FUNC_MIN:
            result[i] = min(s, d);
            break;
        case SCE_GXM_BLEND_FUNC_MAX:
            result[i] = b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMax, { s, d });
            break;
        default:
            // no blending
            result[i] = s;
            break;
        }
    }

    spv::Id blended = b.createCompositeConstruct(v4, result);
    if (base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8 || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8
        || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8 || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8) {
        // The Vita rounds to the nearest 8 bit value. A host is allowed to miss it by more than half a step when it
        // converts the output of a fragment shader, so the value leaves as one that needs no rounding. A surface with
        // a gamma is encoded after this, from the whole value
        const spv::Id scale = b.makeFloatConstant(255.0f);
        const spv::Id half = b.makeFloatConstant(0.5f);
        const spv::Id zeros = b.makeCompositeConstant(v4, { zero, zero, zero, zero });
        const spv::Id ones = b.makeCompositeConstant(v4, { one, one, one, one });
        const spv::Id scales = b.makeCompositeConstant(v4, { scale, scale, scale, scale });
        const spv::Id halves = b.makeCompositeConstant(v4, { half, half, half, half });
        const spv::Id unrounded = blended;
        blended = b.createBuiltinCall(v4, utils.std_builtins, GLSLstd450FClamp, { blended, zeros, ones });
        blended = b.createBinOp(spv::OpFAdd, v4, b.createBinOp(spv::OpFMul, v4, blended, scales), halves);
        const spv::Id rounded = b.createBinOp(spv::OpFDiv, v4, b.createBuiltinCall(v4, utils.std_builtins, GLSLstd450Floor, { blended }), scales);
        for (int i = 0; i < 4; i++)
            result[i] = b.createTriOp(spv::OpSelect, f32, is_srgb, component(unrounded, i), component(rounded, i));
        return b.createCompositeConstruct(v4, result);
    }
    return blended;
}

static spv::Function *make_frag_finalize_function(spv::Builder &b, const SpirvShaderParameters &parameters,
    const SceGxmProgram &program, utils::SpirvUtilFunctions &utils, const FeatureState &features, TranslationState &translate_state) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *frag_fin_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Function *frag_fin_func = b.makeFunctionEntry(
        spv::NoPrecision, b.makeVoidType(), "frag_output_finalize", {}, {},
        decorations, &frag_fin_block);

    if (translate_state.vita_depth_ids[0] != spv::NoResult) {
        // The depth a Vita computes for the pixel, or the one of the host for a triangle or a surface it is not
        // computed for
        const spv::Id f32 = b.makeFloatType(32);
        const spv::Id iv2 = b.makeVectorType(b.makeIntType(32), 2);
        const spv::Id frag_coord = b.createLoad(translate_state.frag_coord_id, spv::NoPrecision);
        std::array<spv::Id, 3> setup;
        for (int i = 0; i < 3; i++)
            setup[i] = b.createLoad(translate_state.vita_depth_ids[i], spv::NoPrecision);
        const spv::Id pixel = b.createUnaryOp(spv::OpConvertFToS, iv2, b.createOp(spv::OpVectorShuffle, b.makeVectorType(f32, 2), { { true, frag_coord }, { true, frag_coord }, { false, 0 }, { false, 1 } }));
        spv::Id valid = spv::NoResult;
        const spv::Id vita_depth = create_vita_depth(b, utils.std_builtins, setup, pixel, valid);
        // frag_init wrote the depth of the OpenGL depth replacement
        const spv::Id host_depth = translate_state.window_depth_id != spv::NoResult ? b.createLoad(translate_state.default_frag_depth_id, spv::NoPrecision) : b.createCompositeExtract(frag_coord, f32, 2);
        b.createStore(b.createTriOp(spv::OpSelect, f32, valid, vita_depth, host_depth), translate_state.default_frag_depth_id);
    }

    const SceGxmParameterType param_type = program.get_fragment_output_type();
    auto vertex_varyings_ptr = program.vertex_varyings();

    Operand color_val_operand;
    color_val_operand.bank = program.is_native_color() ? RegisterBank::OUTPUT : RegisterBank::PRIMATTR;
    color_val_operand.num = 0;
    color_val_operand.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;
    color_val_operand.type = std::get<0>(shader::get_parameter_type_store_and_name(param_type));
    // if the shader tries to write a INT32 or UINT32, it means the raw content
    if (color_val_operand.type == DataType::INT32 || color_val_operand.type == DataType::UINT32)
        color_val_operand.type = (gxm::get_base_format(translate_state.hints->color_format) == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16) ? DataType::F16 : DataType::F32;

    // if the output component count is greater than the surface component count,
    // it means we must pack multiple components (with lower precision) into one of the surface component
    // this is used in assassin creed 3
    if (gxm::get_base_format(translate_state.hints->color_format) == SCE_GXM_COLOR_BASE_FORMAT_F32F32 && vertex_varyings_ptr->output_comp_count > 2) {
        if (color_val_operand.type == DataType::F16)
            color_val_operand.type = DataType::F32;
    }

    spv::Decoration precision = get_data_type_size(color_val_operand.type) < 4 ? spv::DecorationRelaxedPrecision : spv::NoPrecision;
    if (color_val_operand.type == DataType::INT16 || color_val_operand.type == DataType::UINT16)
        // a F16 cannot hold a INT16 or UINT16
        precision = spv::NoPrecision;

    int reg_off = 0;
    if (!program.is_native_color()) {
        reg_off = vertex_varyings_ptr->fragment_output_start;
        if (reg_off != 0) {
            LOG_INFO("Non zero pa offset: {} at {}", reg_off, translate_state.hash.c_str());
        }
    }

    const DataType orig_output_type = color_val_operand.type;
    spv::Id color = utils::load(b, parameters, utils, features, color_val_operand, 0xF, reg_off);

    if (!is_float_data_type(color_val_operand.type))
        color = utils::convert_to_float(b, utils, color, color_val_operand.type, true);

    if (translate_state.blend_dst_id != spv::NoResult) {
        const SceGxmBlendInfo blend = std::bit_cast<SceGxmBlendInfo>(translate_state.hints->shader_blend);
        const spv::Id dst = b.createLoad(translate_state.blend_dst_id, spv::NoPrecision);
        color = make_shader_blend(b, utils, color, dst, blend, gxm::get_base_format(translate_state.hints->color_format), get_is_srgb(b, parameters, translate_state));
    }

    const spv::Id linear_color = color;

    auto load_raw_u16_color = [&]() -> spv::Id {
        // the register holds what the program wrote, bit for bit, but not what the shader blended it into
        if (orig_output_type == DataType::F16 && translate_state.blend_dst_id == spv::NoResult) {
            color_val_operand.type = DataType::UINT16;
            return utils::load(b, parameters, utils, features, color_val_operand, 0xF, reg_off);
        }
        const spv::Id u32 = b.makeUintType(32);
        const spv::Id v2 = b.makeVectorType(b.makeFloatType(32), 2);
        const spv::Id u4 = b.makeVectorType(u32, 4);
        const spv::Id xy = b.createOp(spv::OpVectorShuffle, v2, { { true, linear_color }, { true, linear_color }, { false, 0 }, { false, 1 } });
        const spv::Id zw = b.createOp(spv::OpVectorShuffle, v2, { { true, linear_color }, { true, linear_color }, { false, 2 }, { false, 3 } });
        const spv::Id p0 = b.createBuiltinCall(u32, utils.std_builtins, GLSLstd450PackHalf2x16, { xy });
        const spv::Id p1 = b.createBuiltinCall(u32, utils.std_builtins, GLSLstd450PackHalf2x16, { zw });
        const spv::Id mask = b.makeUintConstant(0xFFFFu);
        const spv::Id shift = b.makeUintConstant(16u);
        const spv::Id c0 = b.createBinOp(spv::OpBitwiseAnd, u32, p0, mask);
        const spv::Id c1 = b.createBinOp(spv::OpShiftRightLogical, u32, p0, shift);
        const spv::Id c2 = b.createBinOp(spv::OpBitwiseAnd, u32, p1, mask);
        const spv::Id c3 = b.createBinOp(spv::OpShiftRightLogical, u32, p1, shift);
        return b.createCompositeConstruct(u4, { c0, c1, c2, c3 });
    };

    if (reads_frag_color(program, *translate_state.hints) && features.should_use_shader_interlock()) {
        spv::Id signed_i32 = b.makeIntType(32);
        spv::Id coord_id = b.createLoad(translate_state.frag_coord_id, spv::NoPrecision);
        spv::Id translated_id = b.createUnaryOp(spv::OpConvertFToS, b.makeVectorType(signed_i32, 4), coord_id);
        translated_id = b.createOp(spv::OpVectorShuffle, b.makeVectorType(signed_i32, 2), { { true, translated_id }, { true, translated_id }, { false, 0 }, { false, 1 } });

        {
            spv::Id old_color = color;
            // if (is_srgb)
            spv::Builder::If cond_builder(get_is_srgb(b, parameters, translate_state), spv::SelectionControlMaskNone, b);

            const spv::Id f32 = b.makeFloatType(32);
            const spv::Id v4 = b.makeVectorType(f32, 4);
            const spv::Id v3 = b.makeVectorType(f32, 3);
            spv::Id rgb = b.createOp(spv::OpVectorShuffle, v3, { { true, color }, { true, color }, { false, 0 }, { false, 1 }, { false, 2 } });
            rgb = linear_to_srgb(b, utils.std_builtins, rgb);
            color = b.createOp(spv::OpVectorShuffle, v4, { { true, rgb }, { true, color }, { false, 0 }, { false, 1 }, { false, 2 }, { false, 6 } });

            b.createNoResultOp(spv::OpImageWrite, { b.createLoad(translate_state.color_attachment_id, spv::NoPrecision), translated_id, color });

            // else (no shader gamma correction, nothing to do)
            cond_builder.makeBeginElse();
            b.createNoResultOp(spv::OpImageWrite, { b.createLoad(translate_state.color_attachment_id, spv::NoPrecision), translated_id, old_color });
            cond_builder.makeEndIf();
        }

        if (features.preserve_f16_nan_as_u16) {
            b.createNoResultOp(spv::OpImageWrite, { b.createLoad(translate_state.color_attachment_raw_id, spv::NoPrecision), translated_id, load_raw_u16_color() });
        }
    } else {
        spv::Id out = b.createVariable(precision, spv::StorageClassOutput, b.makeVectorType(b.makeFloatType(32), 4), "out_color");
        translate_state.interfaces.push_back(out);
        b.addDecoration(out, spv::DecorationLocation, 0);
        b.createStore(color, out);

        if (features.preserve_f16_nan_as_u16) {
            const spv::Id u4 = b.makeVectorType(b.makeUintType(32), 4);
            const spv::Id out_u16_raw = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, u4, "out_color_ui");
            translate_state.interfaces.push_back(out_u16_raw);
            b.addDecoration(out_u16_raw, spv::DecorationLocation, 1);

            b.createStore(load_raw_u16_color(), out_u16_raw);
        }
    }

    if (features.use_mask_bit && !translate_state.is_vulkan)
        discard_masked_fragments(b, translate_state);

    b.makeReturn(false);
    b.setBuildPoint(last_build_point);

    return frag_fin_func;
}

static spv::Function *make_vert_finalize_function(spv::Builder &b, const SpirvShaderParameters &parameters,
    const SceGxmProgram &program, utils::SpirvUtilFunctions &utils, const FeatureState &features, TranslationState &translation_state) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *vert_fin_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Function *vert_fin_func = b.makeFunctionEntry(
        spv::NoPrecision, b.makeVoidType(), "vert_output_finalize", {}, {},
        decorations, &vert_fin_block);

    if (translation_state.window_depth_id != spv::NoResult) {
        const auto zero = b.makeFloatConstant(0.0f);
        b.createStore(b.makeCompositeConstant(b.makeVectorType(b.makeFloatType(32), 2), { zero, zero }), translation_state.window_depth_id);
    }
    gxp::GxmVertexOutputTexCoordInfos coord_infos = {};
    SceGxmVertexProgramOutputs vertex_outputs = gxp::get_vertex_outputs(program, &coord_infos);

    static const auto calculate_copy_comp_count = [](uint8_t info) -> uint8_t {
        // TexCoord info uses preset values described below for determining lengths.
        uint8_t length = 0;
        if (info & 0b001u)
            length += 2; // uses xy
        if (info & 0b010u)
            length += 1; // uses z
        if (info & 0b100u)
            length += 1; // uses w

        return length;
    };

    const VertexProgramOutputPropertiesMap vertex_properties_map{
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_POSITION, { "v_Position", 4, 0 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR0, { "v_Color0", 4, 1 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR1, { "v_Color1", 4, 2 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_FOG, { "v_Fog", 2, 3 } },

        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD0, { "v_TexCoord0", calculate_copy_comp_count(coord_infos[0]), 4 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD1, { "v_TexCoord1", calculate_copy_comp_count(coord_infos[1]), 5 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD2, { "v_TexCoord2", calculate_copy_comp_count(coord_infos[2]), 6 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD3, { "v_TexCoord3", calculate_copy_comp_count(coord_infos[3]), 7 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD4, { "v_TexCoord4", calculate_copy_comp_count(coord_infos[4]), 8 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD5, { "v_TexCoord5", calculate_copy_comp_count(coord_infos[5]), 9 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD6, { "v_TexCoord6", calculate_copy_comp_count(coord_infos[6]), 10 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD7, { "v_TexCoord7", calculate_copy_comp_count(coord_infos[7]), 11 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD8, { "v_TexCoord8", calculate_copy_comp_count(coord_infos[8]), 12 } },
        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD9, { "v_TexCoord9", calculate_copy_comp_count(coord_infos[9]), 13 } },

        { SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE, { "v_Psize", 1, 14 } },
        // TODO: these should be translated to gl_ClipDistance
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP0, { "v_Clip0", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP1, { "v_Clip1", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP2, { "v_Clip2", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP3, { "v_Clip3", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP4, { "v_Clip4", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP5, { "v_Clip5", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP6, { "v_Clip6", 1 } },
        // { SCE_GXM_VERTEX_PROGRAM_OUTPUT_CLIP7, { "v_Clip7", 1 } },
    };

    Operand o_op;
    o_op.bank = RegisterBank::OUTPUT;
    o_op.num = 0;
    o_op.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;

    for (const auto &[vo, properties] : vertex_properties_map) {
        if (vertex_outputs & vo) {
            // TODO: use real component_count, for now only force PSIZE to have a component count of 1 and other to 4
            const int32_t used_component_count = (vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE) ? 1 : 4;
            const spv::Id out_type = utils::make_vector_or_scalar_type(b, b.makeFloatType(32), used_component_count);
            const spv::Id out_var = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, out_type, properties.name.c_str());

            if (vo != SCE_GXM_VERTEX_PROGRAM_OUTPUT_POSITION && vo != SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE)
                // A BuiltIn variable cannot have any Location or Component decorations
                b.addDecoration(out_var, spv::DecorationLocation, properties.location);

            translation_state.interfaces.push_back(out_var);

            // Do store
            const Imm4 load_mask = (vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE) ? 0b1 : 0b1111;
            spv::Id o_val = utils::load(b, parameters, utils, features, o_op, load_mask, 0);

            if (vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_POSITION) {
                b.addDecoration(out_var, spv::DecorationBuiltIn, spv::BuiltInPosition);
                b.addDecoration(out_var, spv::DecorationInvariant);

                // Transform screen space coordinate to ndc when viewport is disabled.
                const spv::Id f32 = b.makeFloatType(32);
                const spv::Id v4 = b.makeVectorType(f32, 4);
                const spv::Id half = b.makeFloatConstant(0.5f);
                const spv::Id one = b.makeFloatConstant(1.0f);
                const spv::Id neg_one = b.makeFloatConstant(-1.0f);
                const spv::Id two = b.makeFloatConstant(2.0f);
                const spv::Id neg_two = b.makeFloatConstant(-2.0f);
                const spv::Id zero = b.makeFloatConstant(0.0f);

                spv::Id screen_scale;
                spv::Id screen_offset;
                // the y axis is inverted in opengl compared to vulkan/gxp
                // do not touch the z and w components
                if (translation_state.is_vulkan) {
                    screen_scale = b.makeCompositeConstant(v4, { two, two, one, one });
                    screen_offset = b.makeCompositeConstant(v4, { neg_one, neg_one, zero, zero });
                } else {
                    screen_scale = b.makeCompositeConstant(v4, { two, neg_two, one, one });
                    screen_offset = b.makeCompositeConstant(v4, { neg_one, one, zero, zero });
                }

                // A Vita snaps the x and y of a vertex on the surface to a sixteenth of a pixel
                const spv::Id v2 = b.makeVectorType(f32, 2);
                const spv::Id sixteen = b.makeCompositeConstant(v2, { b.makeFloatConstant(16.0f), b.makeFloatConstant(16.0f) });
                const auto snap_to_subpixel = [&](spv::Id screen_xy) {
                    // halves go up
                    const spv::Id half = b.makeFloatConstant(0.5f);
                    const spv::Id halves = b.makeCompositeConstant(v2, { half, half });
                    const spv::Id shifted = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpFMul, v2, screen_xy, sixteen), halves);
                    const spv::Id scaled = b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450Floor, { shifted });
                    return b.createBinOp(spv::OpFDiv, v2, scaled, sixteen);
                };
                const auto with_xy = [&](spv::Id xy, spv::Id position) {
                    return b.createOp(spv::OpVectorShuffle, v4, { { true, xy }, { true, position }, { false, 0 }, { false, 1 }, { false, 4 }, { false, 5 } });
                };
                // A Vita draws the corner of a triangle in point mode as a square around it, and of two pixels as far from
                // the corner it takes the one to the left, or above. A host does not: the corner is moved by less than the
                // sixteenth it was snapped to, which leaves no two pixels as far
                const auto move_corner = [&](spv::Id screen_xy) {
                    if (translation_state.render_info_id == spv::NoResult)
                        return screen_xy;
                    spv::Id corner_size = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_corner_size) });
                    corner_size = b.createLoad(corner_size, spv::NoPrecision);
                    const spv::Id is_corner = b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), corner_size, b.makeFloatConstant(0.0f));
                    const spv::Id move = b.createTriOp(spv::OpSelect, f32, is_corner, b.makeFloatConstant(1.0f / 32.0f), b.makeFloatConstant(0.0f));
                    return b.createBinOp(spv::OpFSub, v2, screen_xy, b.createCompositeConstruct(v2, { move, move }));
                };
                const auto load_vertex_uniform = [&](VertUniformFieldId field) {
                    return b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(field) }), spv::NoPrecision);
                };

                // With high accuracy, the position of the vertex on the surface and its w, for the geometry shader
                // which gives the fragment shader the corners of the triangle (see VITA_POSITION_LOCATION)
                spv::Id vita_position = spv::NoResult;
                if (features.emulate_vita_precision) {
                    vita_position = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, v4, "vita_position");
                    b.addDecoration(vita_position, spv::DecorationLocation, VITA_POSITION_LOCATION);
                    translation_state.interfaces.push_back(vita_position);
                }
                // and what the geometry shader clips the triangle to the guard band of a Vita from (see VITA_CLIP_LOCATION)
                spv::Id vita_clip = spv::NoResult, vita_viewport = spv::NoResult;
                if (features.emulate_vita_precision) {
                    vita_clip = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, v4, "vita_clip");
                    b.addDecoration(vita_clip, spv::DecorationLocation, VITA_CLIP_LOCATION);
                    translation_state.interfaces.push_back(vita_clip);
                    vita_viewport = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, v4, "vita_viewport");
                    b.addDecoration(vita_viewport, spv::DecorationLocation, VITA_VIEWPORT_LOCATION);
                    translation_state.interfaces.push_back(vita_viewport);
                    // not clipped: a vertex given on the surface, for which the band was not measured
                    b.createStore(b.makeCompositeConstant(v4, { zero, zero, one, zero }), vita_clip);
                    b.createStore(b.makeCompositeConstant(v4, { one, one, zero, zero }), vita_viewport);
                }
                // and its depth there, which the fragment shader computes the depth of a Vita from (see VITA_DEPTH_LOCATIONS).
                // A negative depth tells that the draw keeps the depth of the host. The depth bias of the draw goes with it
                // (see RenderVertUniformBlock::vita_depth)
                spv::Id vita_depth = spv::NoResult;
                const spv::Id depth_and_bias = b.makeVectorType(f32, 2);
                if (features.emulate_vita_depth) {
                    vita_depth = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, depth_and_bias, "vita_depth");
                    b.addDecoration(vita_depth, spv::DecorationLocation, VITA_VERTEX_DEPTH_LOCATION);
                    translation_state.interfaces.push_back(vita_depth);
                    b.createStore(b.makeCompositeConstant(depth_and_bias, { b.makeFloatConstant(-1.0f), b.makeFloatConstant(0.0f) }), vita_depth);
                }
                const auto store_vita_depth = [&](spv::Id depth) {
                    if (vita_depth == spv::NoResult)
                        return;
                    const spv::Id setting = load_vertex_uniform(VERT_UNIFORM_vita_depth);
                    const spv::Id enabled = b.createBinOp(spv::OpFOrdNotEqual, b.makeBoolType(), setting, zero);
                    b.createStore(b.createCompositeConstruct(depth_and_bias, { b.createTriOp(spv::OpSelect, f32, enabled, depth, b.makeFloatConstant(-1.0f)), setting }), vita_depth);
                };
                // w carries, as two halves, how far the quad covering a line goes past it on either side in normalized
                // device coordinates, in x and y: half the width of the line and a pixel and a half of the surface
                const auto store_vita_position = [&](spv::Id xy, spv::Id w, spv::Id ndc_per_pixel) {
                    if (vita_position == spv::NoResult)
                        return;
                    if (translation_state.render_info_id != spv::NoResult) {
                        spv::Id margin = b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_line_width) }), spv::NoPrecision);
                        margin = b.createBinOp(spv::OpFAdd, f32, b.createBinOp(spv::OpFMul, f32, margin, b.makeFloatConstant(0.5f)), b.makeFloatConstant(1.5f));
                        ndc_per_pixel = b.createBinOp(spv::OpVectorTimesScalar, v2, ndc_per_pixel, margin);
                    }
                    // the viewport of the host is larger by the guard band (see RenderVertUniformBlock::viewport_flip)
                    ndc_per_pixel = b.createBinOp(spv::OpVectorTimesScalar, v2, ndc_per_pixel, b.createCompositeExtract(load_vertex_uniform(VERT_UNIFORM_viewport_flip), f32, 1));
                    ndc_per_pixel = b.createBuiltinCall(v2, utils.std_builtins, GLSLstd450FAbs, { ndc_per_pixel });
                    const spv::Id packed = b.createUnaryOp(spv::OpBitcast, f32, b.createBuiltinCall(b.makeUintType(32), utils.std_builtins, GLSLstd450PackHalf2x16, { ndc_per_pixel }));
                    b.createStore(b.createCompositeConstruct(v4, { b.createCompositeExtract(xy, f32, 0), b.createCompositeExtract(xy, f32, 1), w, packed }), vita_position);
                };

                const spv::Id viewport_flag = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_viewport_flag) });
                const spv::Id pred = b.createOp(spv::OpFOrdLessThan, b.makeBoolType(), { b.createLoad(viewport_flag, spv::NoPrecision), half });
                spv::Builder::If cond_builder(pred, spv::SelectionControlMaskNone, b);

                // the vertex is on the surface already, in the units of screen_width: the pixels the fragment shader works in
                // are units_per_pixel of them
                const spv::Id units_per_pixel = load_vertex_uniform(VERT_UNIFORM_units_per_pixel);
                const spv::Id window_xy = b.createOp(spv::OpVectorShuffle, v2, { { true, o_val }, { true, o_val }, { false, 0 }, { false, 1 } });
                const spv::Id window_snapped = snap_to_subpixel(b.createBinOp(spv::OpFDiv, v2, window_xy, b.createCompositeConstruct(v2, { units_per_pixel, units_per_pixel })));
                const spv::Id window_position = with_xy(b.createBinOp(spv::OpVectorTimesScalar, v2, move_corner(window_snapped), units_per_pixel), o_val);

                spv::Id screen_width = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_screen_width) });
                screen_width = b.createLoad(screen_width, spv::NoPrecision);
                spv::Id screen_height = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_screen_height) });
                screen_height = b.createLoad(screen_height, spv::NoPrecision);

                // o_val2 = (x,y,z,w) * (2/width, -2/height, 1, 1) + (-1,1,0,0)
                const spv::Id screen_coords = b.createCompositeConstruct(v4, { screen_width, screen_height, one, one });
                const spv::Id scale = b.createBinOp(spv::OpFDiv, v4, screen_scale, screen_coords);
                store_vita_position(window_snapped, b.createCompositeExtract(o_val, f32, 3),
                    b.createBinOp(spv::OpVectorTimesScalar, v2, b.createOp(spv::OpVectorShuffle, v2, { { true, scale }, { true, scale }, { false, 0 }, { false, 1 } }), units_per_pixel));
                spv::Id o_val2 = b.createBinOp(spv::OpFMul, v4, window_position, scale);
                o_val2 = b.createBinOp(spv::OpFAdd, v4, o_val2, screen_offset);

                // Window X/Y bypass perspective division on the Vita. Encode them
                // in host clip space while retaining W for varying interpolation.
                const spv::Id position_w = b.createCompositeExtract(o_val, f32, 3);
                const spv::Id homogeneous_scale = b.createCompositeConstruct(v4, { position_w, position_w, one, one });
                o_val2 = b.createBinOp(spv::OpFMul, v4, o_val2, homogeneous_scale);

                // on vulkan this is done using the viewport directly
                if (!translation_state.is_vulkan && translation_state.render_info_id != spv::NoResult) {
                    spv::Id flip_vec_id = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_viewport_flip) });
                    flip_vec_id = b.createLoad(flip_vec_id, spv::NoPrecision);
                    o_val2 = b.createBinOp(spv::OpFMul, v4, o_val2, flip_vec_id);
                }

                b.createStore(o_val2, out_var);

                // Viewport-disabled vertices already contain window-space depth.
                // Forcing them to the far plane hides screen-space UI behind
                // previously rendered geometry even when the guest supplied Z=0.
                // Vita DF32 surfaces retain depths above 1. When the renderer
                // can disable depth clipping, keep that range in host clip space.
                // Other paths retain the normalized-depth fallback.
                spv::Id z_ref = utils::create_access_chain(b, spv::StorageClassOutput, out_var, { b.makeIntConstant(2) });
                spv::Id w_ref = utils::create_access_chain(b, spv::StorageClassOutput, out_var, { b.makeIntConstant(3) });
                spv::Id window_depth = b.createCompositeExtract(o_val, f32, 2);
                const spv::Id unclamped_ref = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_unclamped_depth) });
                const spv::Id unclamped = b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), b.createLoad(unclamped_ref, spv::NoPrecision), zero);
                const spv::Id nonnegative_depth = b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMax, { window_depth, zero });
                const spv::Id normalized_depth = b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FClamp, { window_depth, zero, one });
                window_depth = b.createTriOp(spv::OpSelect, f32, unclamped, nonnegative_depth, normalized_depth);
                store_vita_depth(window_depth);
                if (!translation_state.is_vulkan) {
                    if (translation_state.window_depth_id != spv::NoResult) {
                        const auto active = b.createTriOp(spv::OpSelect, f32, unclamped, one, zero);
                        b.createStore(b.createCompositeConstruct(b.makeVectorType(f32, 2), { window_depth, active }), translation_state.window_depth_id);
                        // Avoid homogeneous clipping; the fragment shader restores window Z.
                        window_depth = b.createTriOp(spv::OpSelect, f32, unclamped, zero, normalized_depth);
                    }
                    if (!features.support_zero_to_one_depth)
                        window_depth = b.createBinOp(spv::OpFSub, f32, b.createBinOp(spv::OpFMul, f32, window_depth, two), one);
                }
                const spv::Id clip_depth = b.createBinOp(spv::OpFMul, f32, window_depth, b.createLoad(w_ref, spv::NoPrecision));
                b.createStore(clip_depth, z_ref);

                cond_builder.makeBeginElse();

                if (translation_state.render_info_id != spv::NoResult) {
                    // through the viewport to the surface, in the pixels the fragment shader works in, snapped, and back
                    const spv::Id w = b.createCompositeExtract(o_val, f32, 3);
                    const spv::Id w_v2 = b.createCompositeConstruct(v2, { w, w });
                    const spv::Id units = load_vertex_uniform(VERT_UNIFORM_units_per_pixel);
                    const spv::Id units_v2 = b.createCompositeConstruct(v2, { units, units });
                    const spv::Id viewport_offset = b.createCompositeConstruct(v2, { load_vertex_uniform(VERT_UNIFORM_viewport_x_offset), load_vertex_uniform(VERT_UNIFORM_viewport_y_offset) });
                    const spv::Id viewport_scale = b.createCompositeConstruct(v2, { load_vertex_uniform(VERT_UNIFORM_viewport_x_scale), load_vertex_uniform(VERT_UNIFORM_viewport_y_scale) });
                    const spv::Id clip_xy = b.createOp(spv::OpVectorShuffle, v2, { { true, o_val }, { true, o_val }, { false, 0 }, { false, 1 } });
                    spv::Id surface_xy = b.createBinOp(spv::OpFDiv, v2, clip_xy, w_v2);
                    surface_xy = b.createBinOp(spv::OpFAdd, v2, b.createBinOp(spv::OpFMul, v2, surface_xy, viewport_scale), viewport_offset);
                    const spv::Id surface_snapped = snap_to_subpixel(b.createBinOp(spv::OpFDiv, v2, surface_xy, units_v2));
                    store_vita_position(surface_snapped, w, b.createBinOp(spv::OpFDiv, v2, units_v2, viewport_scale));
                    if (vita_clip != spv::NoResult) {
                        // the band of a Vita was measured for a surface of this size only
                        const spv::Id boolean = b.makeBoolType();
                        const spv::Id width = b.createBinOp(spv::OpFDiv, f32, load_vertex_uniform(VERT_UNIFORM_screen_width), units);
                        const spv::Id height = b.createBinOp(spv::OpFDiv, f32, load_vertex_uniform(VERT_UNIFORM_screen_height), units);
                        const spv::Id measured = b.createBinOp(spv::OpLogicalAnd, boolean, b.createBinOp(spv::OpFOrdEqual, boolean, width, b.makeFloatConstant(960.0f)), b.createBinOp(spv::OpFOrdEqual, boolean, height, b.makeFloatConstant(544.0f)));
                        const spv::Id host_y = b.createCompositeExtract(load_vertex_uniform(VERT_UNIFORM_viewport_flip), f32, 1);
                        b.createStore(b.createCompositeConstruct(v4, { b.createCompositeExtract(clip_xy, f32, 0), b.createCompositeExtract(clip_xy, f32, 1), units, b.createTriOp(spv::OpSelect, f32, measured, host_y, zero) }), vita_clip);
                        b.createStore(b.createCompositeConstruct(v4, { b.createCompositeExtract(viewport_scale, f32, 0), b.createCompositeExtract(viewport_scale, f32, 1), b.createCompositeExtract(viewport_offset, f32, 0), b.createCompositeExtract(viewport_offset, f32, 1) }), vita_viewport);
                    }
                    spv::Id snapped_xy = b.createBinOp(spv::OpFSub, v2, b.createBinOp(spv::OpFMul, v2, move_corner(surface_snapped), units_v2), viewport_offset);
                    snapped_xy = b.createBinOp(spv::OpFMul, v2, b.createBinOp(spv::OpFDiv, v2, snapped_xy, viewport_scale), w_v2);
                    // a vertex behind the eye is clipped, and a flat viewport has no pixels
                    spv::Id can_snap = b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), w, zero);
                    const spv::Id area = b.createBinOp(spv::OpFMul, f32, b.createCompositeExtract(viewport_scale, f32, 0), b.createCompositeExtract(viewport_scale, f32, 1));
                    can_snap = b.createBinOp(spv::OpLogicalAnd, b.makeBoolType(), can_snap, b.createBinOp(spv::OpFUnordNotEqual, b.makeBoolType(), area, zero));
                    can_snap = b.createCompositeConstruct(b.makeVectorType(b.makeBoolType(), 2), { can_snap, can_snap });
                    o_val = with_xy(b.createTriOp(spv::OpSelect, v2, can_snap, snapped_xy, clip_xy), o_val);
                }

                // shrink to the viewport of the host, which is larger by the guard band, and flip on OpenGL
                if (translation_state.render_info_id != spv::NoResult) {
                    spv::Id flip_vec_id = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_viewport_flip) });
                    flip_vec_id = b.createLoad(flip_vec_id, spv::NoPrecision);
                    o_val = b.createBinOp(spv::OpFMul, out_type, o_val, flip_vec_id);
                }
                b.createStore(o_val, out_var);

                // scale the depth and w coordinate
                if (translation_state.render_info_id != spv::NoResult) {
                    spv::Id z_ref = utils::create_access_chain(b, spv::StorageClassOutput, out_var, { b.makeIntConstant(2) });
                    spv::Id w_ref = utils::create_access_chain(b, spv::StorageClassOutput, out_var, { b.makeIntConstant(3) });
                    spv::Id z = b.createLoad(z_ref, spv::NoPrecision);
                    const spv::Id w = b.createLoad(w_ref, spv::NoPrecision);

                    spv::Id z_offset = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_z_offset) });
                    spv::Id z_scale = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_z_scale) });
                    z_offset = b.createLoad(z_offset, spv::NoPrecision);
                    z_scale = b.createLoad(z_scale, spv::NoPrecision);

                    // screen_z = z_offset + z_scale * (z / w)
                    z = b.createBinOp(spv::OpFDiv, f32, z, w);
                    z = b.createBinOp(spv::OpFMul, f32, z, z_scale);
                    z = b.createBinOp(spv::OpFAdd, f32, z, z_offset);

                    // z values below 0 get clamped
                    z = b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMax, { z, zero });
                    store_vita_depth(z);

                    if (!translation_state.is_vulkan && !features.support_zero_to_one_depth) {
                        // convert [0,1] depth range (gxp, vulkan) to [-1,1] depth range (opengl)
                        z = b.createBinOp(spv::OpFMul, f32, z, b.makeFloatConstant(2.0f));
                        z = b.createBinOp(spv::OpFAdd, f32, z, b.makeFloatConstant(-1.0f));
                    }

                    // multiply by w because it will be re-divided by w during screen normalization
                    z = b.createBinOp(spv::OpFMul, f32, z, w);

                    b.createStore(z, z_ref);
                }

                cond_builder.makeEndIf();
            } else if (vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE) {
                b.addDecoration(out_var, spv::DecorationBuiltIn, spv::BuiltInPointSize);
                b.createStore(o_val, out_var);
            } else if (vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR0 || vo == SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR1) {
                const spv::Id zero = utils::make_uniform_vector_from_type(b, out_type, 0.0f);
                const spv::Id one = utils::make_uniform_vector_from_type(b, out_type, 1.0f);
                o_val = b.createBuiltinCall(out_type, utils.std_builtins, GLSLstd450FClamp, { o_val, zero, one });
                b.createStore(o_val, out_var);
            } else {
                b.createStore(o_val, out_var);
            }

            o_op.num += properties.component_count;
        }
    }

    // The corners of triangles drawn as points are squares as wide as the points and lines (see
    // RenderVertUniformBlock::corner_size). OpenGL takes it from glPointSize
    if (translation_state.is_vulkan && translation_state.render_info_id != spv::NoResult && !(vertex_outputs & SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE)) {
        const spv::Id f32 = b.makeFloatType(32);
        const spv::Id point_size = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, f32, "corner_point_size");
        b.addDecoration(point_size, spv::DecorationBuiltIn, spv::BuiltInPointSize);
        translation_state.interfaces.push_back(point_size);
        spv::Id corner_size = utils::create_access_chain(b, spv::StorageClassUniform, translation_state.render_info_id, { b.makeIntConstant(VERT_UNIFORM_corner_size) });
        corner_size = b.createLoad(corner_size, spv::NoPrecision);
        b.createStore(b.createBuiltinCall(f32, utils.std_builtins, GLSLstd450FMax, { corner_size, b.makeFloatConstant(1.0f) }), point_size);
    }

    b.makeReturn(false);
    b.setBuildPoint(last_build_point);

    return vert_fin_func;
}

static spv::Function *make_frag_initialize_function(spv::Builder &b, TranslationState &translate_state, bool discard_disabled_side) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *frag_init_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Function *frag_init_func = b.makeFunctionEntry(
        spv::NoPrecision, b.makeVoidType(), "frag_init", {}, {},
        decorations, &frag_init_block);

    if (translate_state.default_frag_depth_id != spv::NoResult && translate_state.window_depth_id != spv::NoResult) {
        const auto f32 = b.makeFloatType(32);
        const auto value = b.createLoad(translate_state.window_depth_id, spv::NoPrecision);
        const auto depth = b.createCompositeExtract(value, f32, 0);
        const auto flag = b.createCompositeExtract(value, f32, 1);
        const auto active = b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), flag, b.makeFloatConstant(0.5f));
        const auto ordinary_depth = b.createCompositeExtract(b.createLoad(translate_state.frag_coord_id, spv::NoPrecision), f32, 2);
        b.createStore(b.createTriOp(spv::OpSelect, f32, active, depth, ordinary_depth), translate_state.default_frag_depth_id);
    }

    if (!discard_disabled_side) {
        b.makeReturn(false);
        b.setBuildPoint(last_build_point);
        return frag_init_func;
    }

    // Note! We use CCW as Front face, however we invert the coordinates so the front face is actually CW, identical to GXM (GXM also has front-face as CW)
    spv::Id booltype = b.makeBoolType();
    spv::Id zero = b.makeFloatConstant(0.0f);

    spv::Id front_disabled = utils::create_access_chain(b, spv::StorageClassUniform, translate_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_front_disabled) });
    spv::Id back_disabled = utils::create_access_chain(b, spv::StorageClassUniform, translate_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_back_disabled) });
    // (true for a line drawn as a quad, which may face either way)
    const spv::Id front_facing = b.createLoad(translate_state.front_facing_id, spv::NoPrecision);

    spv::Id pred = b.createOp(spv::OpLogicalAnd, booltype, { b.createBinOp(spv::OpFOrdNotEqual, booltype, b.createLoad(front_disabled, spv::NoPrecision), zero), front_facing });

    spv::Builder::If front_disabled_cond_builder(pred, spv::SelectionControlMaskNone, b);
    b.makeStatementTerminator(spv::OpKill, "kill");
    front_disabled_cond_builder.makeEndIf();

    pred = b.createOp(spv::OpLogicalAnd, booltype, { b.createBinOp(spv::OpFOrdNotEqual, booltype, b.createLoad(back_disabled, spv::NoPrecision), zero), b.createUnaryOp(spv::OpLogicalNot, booltype, front_facing) });

    spv::Builder::If back_disabled_cond_builder(pred, spv::SelectionControlMaskNone, b);
    b.makeStatementTerminator(spv::OpKill, "kill");
    back_disabled_cond_builder.makeEndIf();

    b.makeReturn(false);
    b.setBuildPoint(last_build_point);

    return frag_init_func;
}

static void generate_update_mask_body(spv::Builder &b, TranslationState &translate_state) {
    const spv::Id writing_mask_var = utils::create_access_chain(b, spv::StorageClassUniform, translate_state.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_writing_mask) });
    const spv::Id writing_mask = b.createLoad(writing_mask_var, spv::NoPrecision);

    const spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
    const spv::Id mask_v = b.createCompositeConstruct(v4, { writing_mask, writing_mask, writing_mask, writing_mask });

    const spv::Id out = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, v4, "out_color");
    translate_state.interfaces.push_back(out);
    b.addDecoration(out, spv::DecorationLocation, 0);

    b.createStore(mask_v, out);
}

static SpirvCode convert_gxp_to_spirv_impl(const SceGxmProgram &program, const std::string &shader_hash, const FeatureState &features, TranslationState &translation_state, bool force_shader_debug, const std::function<bool(const std::string &ext, const std::string &dump)> &dumper) {
    SpirvCode spirv;

    SceGxmProgramType program_type = program.get_type();

    // SPV 1.3 is only supported by Vulkan 1.1
    // OpenGL only supports SPIR-V 1.0, the GLSL target is not given to the driver
    const unsigned int spv_version = translation_state.is_target_glsl ? spv::Spv_1_3 : spv::Spv_1_0;

    spv::SpvBuildLogger spv_logger;
    spv::Builder b(spv_version, 0x1337 << 12, &spv_logger);
    b.setEmitSpirvDebugInfo();
    b.setDebugMainSourceFile(shader_hash);
    b.addSourceExtension("gxp");
    if (features.enable_memory_mapping)
        b.setMemoryModel(spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450);
    else
        b.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);

    // Capabilities
    b.addCapability(spv::CapabilityShader);
    if (translation_state.is_fragment)
        b.addCapability(spv::CapabilityImageQuery);
    if (features.support_unknown_format)
        b.addCapability(spv::CapabilityStorageImageReadWithoutFormat);
    if (features.enable_memory_mapping) {
        b.addExtension("SPV_KHR_physical_storage_buffer");
        b.addCapability(spv::CapabilityPhysicalStorageBufferAddresses);
    }

    NonDependentTextureQueryCallInfos texture_queries;
    utils::SpirvUtilFunctions utils;
    utils.std_builtins = b.import("GLSL.std.450");

    std::string entry_point_name;
    spv::ExecutionModel execution_model;

    translation_state.hash = shader_hash;

    switch (program_type) {
    default:
        LOG_ERROR("Unknown GXM program type");
        [[fallthrough]];
    // fallthrough
    case Vertex:
        entry_point_name = "main_vs";
        execution_model = spv::ExecutionModelVertex;
        break;
    case Fragment:
        entry_point_name = "main_fs";
        execution_model = spv::ExecutionModelFragment;
        break;
    }

    std::stringstream disasm_dump;

    // Put disasm storage
    disasm::disasm_storage = &disasm_dump;

    // Entry point
    spv::Function *spv_func_main = b.makeEntryPoint(entry_point_name.c_str());
    spv::Function *end_hook_func = nullptr;
    spv::Function *begin_hook_func = nullptr;

    std::vector<spv::Id> empty_args;

    if (translation_state.is_vulkan && !features.enable_memory_mapping)
        // core in spv 1.3
        b.addExtension("SPV_KHR_storage_buffer_storage_class");

    if (translation_state.is_vulkan && features.emulate_vita_precision && features.use_f16_conversion && features.f16_float_controls) {
        // with high accuracy the conversions to halves round to the nearest even and keep the subnormals, as a Vita
        // does, where packHalf2x16 may truncate. Not otherwise: on a Vega iGPU they made a frame 10% slower.
        b.addExtension("SPV_KHR_float_controls");
        b.addCapability(spv::CapabilityFloat16);
        b.addCapability(spv::CapabilityRoundingModeRTE);
        b.addCapability(spv::CapabilityDenormPreserve);
        b.addExecutionMode(spv_func_main, spv::ExecutionModeRoundingModeRTE, 16);
        b.addExecutionMode(spv_func_main, spv::ExecutionModeDenormPreserve, 16);
    }

    // Lock/unlock and read texel for shader interlock. Texture barrier will have glTextureBarrier() called so we don't
    // have to worry too much. Texture barrier will not be accurate and may be broken though.
    if (program_type == SceGxmProgramType::Fragment) {
        // in Vulkan, the coordinate (-1,-1) is in the top-left quadrant whereas it is in the bottom left quadrant in opengl
        if (translation_state.is_vulkan)
            b.addExecutionMode(spv_func_main, spv::ExecutionModeOriginUpperLeft);
        else
            b.addExecutionMode(spv_func_main, spv::ExecutionModeOriginLowerLeft);

        if (reads_frag_color(program, *translation_state.hints) && features.should_use_shader_interlock()) {
            b.addExecutionMode(spv_func_main, spv::ExecutionModeSampleInterlockOrderedEXT);
            // the padding of the quad that covers a line is discarded after these tests: a line that would write depth
            // or stencil there is not drawn as a quad (see renderer::uses_vita_lines)
            b.addExecutionMode(spv_func_main, spv::ExecutionModeEarlyFragmentTests);
            b.addExtension("SPV_EXT_fragment_shader_interlock");
            b.addCapability(spv::CapabilityFragmentShaderSampleInterlockEXT);

            if (!translation_state.is_vulkan)
                b.createNoResultOp(spv::OpBeginInvocationInterlockEXT);
        }
    }

    if (!translation_state.is_maskupdate) {
        const bool early_depth = program.is_fragment() && reads_frag_color(program, *translation_state.hints) && features.should_use_shader_interlock();
        if (!translation_state.is_vulkan && translation_state.hints->gl_depth_replacement && !early_depth) {
            const auto storage = program.is_fragment() ? spv::StorageClassInput : spv::StorageClassOutput;
            translation_state.window_depth_id = b.createVariable(spv::NoPrecision, storage, b.makeVectorType(b.makeFloatType(32), 2), "v_WindowDepth");
            // Game varyings occupy locations 1..13; position and point size are built-ins.
            b.addDecoration(translation_state.window_depth_id, spv::DecorationLocation, 15);
            b.addDecoration(translation_state.window_depth_id, spv::DecorationNoPerspective);
            translation_state.interfaces.push_back(translation_state.window_depth_id);
            if (program.is_fragment()) {
                translation_state.default_frag_depth_id = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, b.makeFloatType(32), "gl_FragDepth");
                b.addDecoration(translation_state.default_frag_depth_id, spv::DecorationBuiltIn, spv::BuiltInFragDepth);
            }
        }
        if (program.is_fragment() && features.emulate_vita_depth && translation_state.hints->vita_depth && translation_state.default_frag_depth_id == spv::NoResult) {
            translation_state.default_frag_depth_id = b.createVariable(spv::NoPrecision, spv::StorageClassOutput, b.makeFloatType(32), "gl_FragDepth");
            b.addDecoration(translation_state.default_frag_depth_id, spv::DecorationBuiltIn, spv::BuiltInFragDepth);
        }
    }

    // Generate parameters
    SpirvShaderParameters parameters = create_parameters(b, program, utils, features, translation_state, program_type, texture_queries);
    parameters.default_frag_depth_id = translation_state.default_frag_depth_id;

    if (!translation_state.is_maskupdate) {
        if (program.is_fragment()) {
            if (!translation_state.is_vulkan && (features.discard_disabled_side || translation_state.default_frag_depth_id != spv::NoResult))
                begin_hook_func = make_frag_initialize_function(b, translation_state, features.discard_disabled_side);

            end_hook_func = make_frag_finalize_function(b, parameters, program, utils, features, translation_state);
        } else {
            end_hook_func = make_vert_finalize_function(b, parameters, program, utils, features, translation_state);
        }

        for (auto &var_to_reg : translation_state.var_to_regs) {
            create_input_variable(b, parameters, utils, features, translation_state, "", var_to_reg.pa ? RegisterBank::PRIMATTR : RegisterBank::SECATTR,
                var_to_reg.offset, spv::NoResult, var_to_reg.size, var_to_reg.var, var_to_reg.dtype, var_to_reg.convert_to_float);
        }

        // Initialize vertex output to 0
        if (program.is_vertex()) {
            spv::Id i32_type = b.makeIntType(32);
            spv::Id ite = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, i32_type, "i");
            spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
            spv::Id rezero = b.makeFloatConstant(0.0f);
            spv::Id rezero_v = b.makeCompositeConstant(v4, { rezero, rezero, rezero, rezero });
            utils::make_for_loop(b, ite, b.makeIntConstant(0), b.makeIntConstant(REG_O_COUNT / 4), [&]() {
                spv::Id dest = utils::create_access_chain(b, spv::StorageClassPrivate, parameters.outs, { b.createLoad(ite, spv::NoPrecision) });
                b.createStore(rezero_v, dest);
            });
        }

        generate_shader_body(b, parameters, program, features, utils, begin_hook_func, end_hook_func, texture_queries, translation_state.render_info_id, spv_func_main, translation_state.interfaces);
    } else {
        generate_update_mask_body(b, translation_state);
    }
    b.leaveFunction();

    // Add entry point to Builder
    auto entrypoint = b.addEntryPoint(execution_model, spv_func_main, entry_point_name.c_str());
    for (auto &i : translation_state.interfaces) {
        entrypoint->addIdOperand(i);
    }

    auto spirv_log = spv_logger.getAllMessages();
    if (!spirv_log.empty())
        LOG_ERROR("SPIR-V Error:\n{}", spirv_log);

    if (dumper) {
        dumper("dsm", disasm_dump.str());
    }

    b.dump(spirv);

    if (LOG_SHADER_CODE || force_shader_debug) {
        std::string spirv_dump;
        spirv_disasm_print(spirv, &spirv_dump);
        if (dumper) {
            dumper("spv", spirv_dump);
        }
    }

    if (DUMP_SPIRV_BINARIES) {
        // TODO: use base path host var
        std::ofstream spirv_dump(shader_hash + ".spv", std::ios::binary);
        spirv_dump.write(reinterpret_cast<char *>(&spirv), spirv.size() * sizeof(uint32_t));
        spirv_dump.close();
    }

    return spirv;
}

static std::string convert_spirv_to_glsl(const std::string &shader_name, SpirvCode &spirv_binary, const FeatureState &features, TranslationState &translation_state) {
    spirv_cross::CompilerGLSL glsl(std::move(spirv_binary));

    spirv_cross::CompilerGLSL::Options options;

#ifdef __ANDROID__
    options.fragment.default_float_precision = options.Highp;
    options.version = 320;
    options.es = true;
#else
    // the functions of GL_AMD_gpu_shader_half_float, such as packFloat2x16, need GLSL 4.50
    options.version = features.use_f16_conversion ? 450 : 430;
    options.es = false;
    options.enable_420pack_extension = true;
#endif

    // TODO: this might be needed in the future
    // options.vertex.flip_vert_y = true;

    glsl.set_common_options(options);
    glsl.add_header_line("// Shader Name: " + shader_name);

    if (features.direct_fragcolor && translation_state.last_frag_data_id != spv::NoResult) {
        // The first 0 is the input attachment index, which we specified as 0 for last_frag_data
        // the second 0 is the color location, we want what is gl_LastFragData[0]
        glsl.remap_ext_framebuffer_fetch(0, 0, true);
    }

    if (translation_state.frag_coord_id != spv::NoResult) {
        glsl.set_remapped_variable_state(translation_state.frag_coord_id, true);
    }
    if (features.support_shader_interlock) {
        glsl.require_extension("GL_ARB_fragment_shader_interlock");
    }
    // Compile to GLSL, ready to give to GL driver.
    std::string source = glsl.compile();
    return source;
}

// ***********************
// * Functions (utility) *
// ***********************

void spirv_disasm_print(const usse::SpirvCode &spirv_binary, std::string *spirv_dump) {
    std::stringstream spirv_disasm;
    spv::Disassemble(spirv_disasm, spirv_binary);

    if (spirv_dump) {
        *spirv_dump = spirv_disasm.str();
    }

    LOG_DEBUG("SPIR-V Disassembly:\n{}", spirv_dump ? *spirv_dump : spirv_disasm.str());
}

static spv::ImageFormat translate_color_format(const SceGxmColorBaseFormat format) {
    switch (format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
        return spv::ImageFormat::ImageFormatRgba8;

    case SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8:
        return spv::ImageFormat::ImageFormatRgba8Snorm;

    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10:
        return spv::ImageFormat::ImageFormatRgba16f;

    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return spv::ImageFormat::ImageFormatRgb10A2;

    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return spv::ImageFormat::ImageFormatR11fG11fB10f;

    case SCE_GXM_COLOR_BASE_FORMAT_F32F32:
        return spv::ImageFormat::ImageFormatRg32f;

    default:
        return spv::ImageFormat::ImageFormatRgba8;
    }
}

// ***************************
// * Functions (exposed API) *
// ***************************

GeneratedShader convert_gxp(const SceGxmProgram &program, const std::string &shader_hash, const FeatureState &features, const Target target, const Hints &hints, bool maskupdate,
    bool force_shader_debug, const std::function<bool(const std::string &ext, const std::string &dump)> &dumper) {
    TranslationState translation_state;
    translation_state.is_fragment = program.is_fragment();
    translation_state.is_maskupdate = maskupdate;
    translation_state.is_target_glsl = (target == Target::GLSLOpenGL);
    translation_state.is_vulkan = (target == Target::SpirVVulkan);
    translation_state.hints = &hints;

    if (!features.support_unknown_format) {
        // take the color format of the current surface, hoping the shader is not used on two surfaces with different formats (this should be the case)
        translation_state.image_storage_format = translate_color_format(gxm::get_base_format(hints.color_format));
    }

    // OpenGL SPIR-V has no Float16 capability: pack halves with packHalf2x16 there, also when the renderer turned the
    // AMD half conversion on for GLSL and the shaders were switched to SPIR-V afterwards
    FeatureState features_without_f16;
    const FeatureState *used_features = &features;
    if (target == Target::SpirVOpenGL && features.use_f16_conversion) {
        features_without_f16 = features;
        features_without_f16.use_f16_conversion = false;
        used_features = &features_without_f16;
    }

    GeneratedShader shader{};
    shader.spirv = convert_gxp_to_spirv_impl(program, shader_hash, *used_features, translation_state, force_shader_debug, dumper);

    if (translation_state.is_target_glsl) {
        // also generate the glsl file
        // this destroys shader.spirv
        shader.glsl = convert_spirv_to_glsl(shader_hash, shader.spirv, features, translation_state);

        if (LOG_SHADER_CODE || force_shader_debug) {
            LOG_INFO("Generated GLSL:\n{}", shader.glsl);
        }

        if (dumper) {
            if (program.is_fragment()) {
                dumper("frag", shader.glsl);
            } else {
                dumper("vert", shader.glsl);
            }
        }
    }

    return shader;
}

void convert_gxp_to_glsl_from_filepath(const std::string &shader_filepath_utf8) {
    std::vector<char> gxp_program(0);
    fs::path shader_filepath_str = fs_utils::utf8_to_path(shader_filepath_utf8);
    if (!fs_utils::read_data(shader_filepath_str, gxp_program))
        return;

    FeatureState features{
        .support_shader_interlock = true,
        .direct_fragcolor = false
    };

    // use some default hints because we don't have them available
    Hints hints{
        .attributes = nullptr,
        .color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
    };
    std::fill_n(hints.vertex_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::fill_n(hints.fragment_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);

    convert_gxp(*reinterpret_cast<SceGxmProgram *>(gxp_program.data()), shader_filepath_str.filename().string(), features, shader::Target::GLSLOpenGL, hints, false, true);
}

} // namespace shader

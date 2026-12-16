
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

#include <shader/spirv_recompiler.h>
#include <shader/uniform_block.h>
#include <shader/usse_decoder_helpers.h>
#include <shader/usse_disasm.h>
#include <shader/usse_translator.h>
#include <shader/usse_types.h>

#include <gxm/functions.h>
#include <util/log.h>

#include <SPIRV/GLSL.std.450.h>
#include <SPIRV/SpvBuilder.h>

#include <functional>

using namespace shader;
using namespace usse;

// Return the uv coefficients (a v4f32), each in [0,1]
// coords are the normalized coordinates in the sampled image
static spv::Id get_uv_coeffs(spv::Builder &b, const spv::Id std_builtins, spv::Id sampled_image, spv::Id coords, spv::Id lod = spv::NoResult) {
    // https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#textures-texel-filtering
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v2f32 = b.makeVectorType(f32, 2);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id v2i32 = b.makeVectorType(i32, 2);

    if (lod == spv::NoResult) {
        // compute the lod here
        const spv::Id query_lod = b.createOp(spv::OpImageQueryLod, v2f32, { sampled_image, coords });
        lod = b.createOp(spv::OpVectorExtractDynamic, f32, { query_lod, b.makeIntConstant(0) });
    }

    const spv::Id layer = b.createUnaryOp(spv::OpConvertFToS, i32, lod);

    // first we need to get the image size
    const spv::Id image_type = b.makeImageType(f32, spv::Dim2D, false, false, false, 1, spv::ImageFormatUnknown);
    const spv::Id image = b.createUnaryOp(spv::OpImage, image_type, sampled_image);
    spv::Id image_size = b.createOp(spv::OpImageQuerySizeLod, v2i32, { image, layer });
    image_size = b.createUnaryOp(spv::OpConvertSToF, v2f32, image_size);

    // un-normalize the coordinates
    coords = b.createBinOp(spv::OpFMul, v2f32, coords, image_size);

    // subtract 0.5 to each coord
    const spv::Id half = b.makeFloatConstant(0.5f);
    const spv::Id v2half = b.makeCompositeConstant(v2f32, { half, half });
    coords = b.createBinOp(spv::OpFSub, v2f32, coords, v2half);

    // the uv coefficients are the fractional values
    return b.setPrecision(b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fract, { coords }), spv::DecorationRelaxedPrecision);
}

// Sample an upscaled surface with the footprint bilinear filtering has on the Vita:
// blur passes minify or sample between texels to average them, which a higher resolution defeats
static spv::Id sample_upscaled_surface(spv::Builder &b, const spv::Id std_builtins, const SpirvShaderParameters &params, spv::Id sampled_image, spv::Id coords, spv::Id is_filter) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id v2f32 = b.makeVectorType(f32, 2);
    const spv::Id v2i32 = b.makeVectorType(b.makeIntType(32), 2);
    const spv::Id zero = b.makeFloatConstant(0.0f);
    const spv::Id one = b.makeFloatConstant(1.0f);
    const spv::Id half = b.makeFloatConstant(0.5f);
    const spv::Id v2half = b.makeCompositeConstant(v2f32, { half, half });
    const spv::Id v2one = b.makeCompositeConstant(v2f32, { one, one });
    const spv::Id two = b.makeFloatConstant(2.0f);
    const spv::Id v2two = b.makeCompositeConstant(v2f32, { two, two });

    const auto load_uniform = [&](uint32_t field) {
        return b.createLoad(utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(field) }), spv::NoPrecision);
    };
    const spv::Id surface_lod = load_uniform(FRAG_UNIFORM_surface_lod);

    spv::Id query_lod = b.createOp(spv::OpImageQueryLod, v2f32, { sampled_image, coords });
    query_lod = b.createOp(spv::OpVectorExtractDynamic, f32, { query_lod, b.makeIntConstant(1) });
    const spv::Id minification = b.createBuiltinCall(f32, std_builtins, GLSLstd450FClamp, { query_lod, zero, one });

    // where the Vita would have sampled: at the center of the native pixel
    const spv::Id frag_scale = load_uniform(FRAG_UNIFORM_res_multiplier);
    const spv::Id v2frag_scale = b.createCompositeConstruct(v2f32, { frag_scale, frag_scale });
    spv::Id frag_coord = b.createLoad(params.frag_coord_id, spv::NoPrecision);
    frag_coord = b.createOp(spv::OpVectorShuffle, v2f32, { { true, frag_coord }, { true, frag_coord }, { false, 0 }, { false, 1 } });
    spv::Id native_center = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Floor, { b.createBinOp(spv::OpFDiv, v2f32, frag_coord, v2frag_scale) });
    native_center = b.createBinOp(spv::OpFMul, v2f32, b.createBinOp(spv::OpFAdd, v2f32, native_center, v2half), v2frag_scale);
    const spv::Id offset = b.createBinOp(spv::OpFSub, v2f32, native_center, frag_coord);
    spv::Id native_coords = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fma, { b.createUnaryOp(spv::OpDPdx, v2f32, coords), b.createCompositeConstruct(v2f32, { b.createCompositeExtract(offset, f32, 0), b.createCompositeExtract(offset, f32, 0) }), coords });
    native_coords = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fma, { b.createUnaryOp(spv::OpDPdy, v2f32, coords), b.createCompositeConstruct(v2f32, { b.createCompositeExtract(offset, f32, 1), b.createCompositeExtract(offset, f32, 1) }), native_coords });

    // 0 on a native texel center (no filtering), 1 on a corner (average of 4 texels)
    const spv::Id image_type = b.makeImageType(f32, spv::Dim2D, false, false, false, 1, spv::ImageFormatUnknown);
    const spv::Id image = b.createUnaryOp(spv::OpImage, image_type, sampled_image);
    const spv::Id size = b.createUnaryOp(spv::OpConvertSToF, v2f32, b.createOp(spv::OpImageQuerySizeLod, v2i32, { image, b.makeIntConstant(0) }));
    const spv::Id scale = b.createBuiltinCall(f32, std_builtins, GLSLstd450Exp2, { surface_lod });
    const spv::Id native_size = b.createBinOp(spv::OpFDiv, v2f32, size, b.createCompositeConstruct(v2f32, { scale, scale }));
    spv::Id phase = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fma, { native_coords, native_size, b.createUnaryOp(spv::OpFNegate, v2f32, v2half) });
    phase = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fract, { phase });
    phase = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450FAbs, { b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Fma, { phase, v2two, b.createUnaryOp(spv::OpFNegate, v2f32, v2one) }) });
    phase = b.createBinOp(spv::OpFSub, v2f32, v2one, phase);
    phase = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { b.createCompositeExtract(phase, f32, 0), b.createCompositeExtract(phase, f32, 1) });

    // a magnified surface keeps its resolution
    const spv::Id not_magnified = b.createBuiltinCall(f32, std_builtins, GLSLstd450FClamp, { b.createBuiltinCall(f32, std_builtins, GLSLstd450Fma, { query_lod, two, one }), zero, one });

    // filters with taps on texel centers rely on each tap averaging a whole native texel
    phase = b.createTriOp(spv::OpSelect, f32, is_filter, one, phase);
    phase = b.createBinOp(spv::OpFMul, f32, phase, not_magnified);

    const spv::Id footprint = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { minification, phase });
    const spv::Id lod = b.createBinOp(spv::OpFMul, f32, footprint, surface_lod);

    const spv::Id v4f32 = b.makeVectorType(f32, 4);
    const spv::Id result = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, v4f32, "surface_footprint");
    spv::Builder::If cond_builder(b.createBinOp(spv::OpFOrdGreaterThan, b.makeBoolType(), lod, zero), spv::SelectionControlMaskNone, b);

    // A single sample of the native sized mip level snaps to the native texel grid, which makes the blur
    // lag behind a smoothly moving light. 2x2 samples one level lower give the same width without it.
    const spv::Id level = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { b.createBinOp(spv::OpFSub, f32, lod, one), zero });
    spv::Id spread = b.createBinOp(spv::OpFMul, f32, b.makeFloatConstant(0.35f), b.createBuiltinCall(f32, std_builtins, GLSLstd450Exp2, { lod }));
    spread = b.createBinOp(spv::OpFMul, f32, spread, b.createBuiltinCall(f32, std_builtins, GLSLstd450FMin, { lod, one }));
    const spv::Id spread_uv = b.createBinOp(spv::OpFDiv, v2f32, b.createCompositeConstruct(v2f32, { spread, spread }), size);
    const spv::Id spread_x = b.createCompositeExtract(spread_uv, f32, 0);
    const spv::Id spread_y = b.createCompositeExtract(spread_uv, f32, 1);
    const spv::Id neg_x = b.createUnaryOp(spv::OpFNegate, f32, spread_x);
    const spv::Id neg_y = b.createUnaryOp(spv::OpFNegate, f32, spread_y);
    spv::Id sum = spv::NoResult;
    for (const auto &[dx, dy] : { std::pair{ neg_x, neg_y }, std::pair{ spread_x, neg_y }, std::pair{ neg_x, spread_y }, std::pair{ spread_x, spread_y } }) {
        const spv::Id tap_coords = b.createBinOp(spv::OpFAdd, v2f32, coords, b.createCompositeConstruct(v2f32, { dx, dy }));
        const spv::Id tap = b.createOp(spv::OpImageSampleExplicitLod, v4f32, { sampled_image, tap_coords, spv::ImageOperandsLodMask, level });
        sum = (sum == spv::NoResult) ? tap : b.createBinOp(spv::OpFAdd, v4f32, sum, tap);
    }
    const spv::Id quarter = b.makeFloatConstant(0.25f);
    b.createStore(b.createBinOp(spv::OpVectorTimesScalar, v4f32, sum, quarter), result);

    cond_builder.makeBeginElse();
    b.createStore(b.createOp(spv::OpImageSampleExplicitLod, v4f32, { sampled_image, coords, spv::ImageOperandsLodMask, zero }), result);
    cond_builder.makeEndIf();

    return b.createLoad(result, spv::NoPrecision);
}

// Sample a 2D texture as the Vita does: the coordinates have 6 fractional bits in texels, and when the uniforms
// tell to, the texture with 8-bit components is filtered in the shader, rounded to 8 bits after each of the two
// lerps, and its levels are picked with the level of detail of the Vita, each filtered the same way. These slow down a GPU bound game a lot,
// so this is only done with high accuracy.
static spv::Id sample_like_vita(spv::Builder &b, const spv::Id std_builtins, const SpirvShaderParameters &params, spv::Id tex, spv::Id coords, int texture_index,
    const std::function<spv::Id(spv::Id, spv::Id, spv::Id)> &host_sample) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id v2f32 = b.makeVectorType(f32, 2);
    const spv::Id v4f32 = b.makeVectorType(f32, 4);
    const spv::Id v2i32 = b.makeVectorType(b.makeIntType(32), 2);
    const spv::Id bool_type = b.makeBoolType();

    const auto splat2 = [&](float value) {
        const spv::Id constant = b.makeFloatConstant(value);
        return b.makeCompositeConstant(v2f32, { constant, constant });
    };
    const auto splat4 = [&](float value) {
        const spv::Id constant = b.makeFloatConstant(value);
        return b.makeCompositeConstant(v4f32, { constant, constant, constant, constant });
    };

    if (b.getNumComponents(coords) > 2)
        coords = b.createOp(spv::OpVectorShuffle, v2f32, { { true, coords }, { true, coords }, { false, 0 }, { false, 1 } });

    const spv::Id image_type = b.makeImageType(f32, spv::Dim2D, false, false, false, 1, spv::ImageFormatUnknown);
    const spv::Id image = b.createUnaryOp(spv::OpImage, image_type, tex);
    const spv::Id size = b.createUnaryOp(spv::OpConvertSToF, v2f32, b.createOp(spv::OpImageQuerySizeLod, v2i32, { image, b.makeIntConstant(0) }));

    // The coordinates in 1/64 of a texel of the first level. A Vita first cuts a coordinate to 18 bits under 1,
    // towards 0, which is 1/64 of a texel of the widest texture, then cuts its product with the size, down.
    // (The product is exact in a float for a size of up to 8 significant bits.)
    const spv::Id subtexels = b.createBinOp(spv::OpFMul, v2f32, size, splat2(64.0f));
    spv::Id position = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Trunc, { b.createBinOp(spv::OpFMul, v2f32, coords, splat2(262144.0f)) });
    position = b.createBinOp(spv::OpFMul, v2f32, b.createBinOp(spv::OpFMul, v2f32, position, size), splat2(1.0f / 4096.0f));
    position = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Floor, { position });
    // the host samples just past the 1/64 of a texel: its filter weights have 8 bits at least
    const spv::Id snapped = b.createBinOp(spv::OpFDiv, v2f32, b.createBinOp(spv::OpFAdd, v2f32, position, splat2(1.0f / 16.0f)), subtexels);

    // the gradients are taken outside of the branches: the derivatives of a quad need all its fragments to run
    // the same instruction, and the branches depend on the lod of each
    const spv::Id ddx = b.createUnaryOp(spv::OpDPdx, v2f32, coords);
    const spv::Id ddy = b.createUnaryOp(spv::OpDPdy, v2f32, coords);

    // The Vita does not take the logarithm of the texels a pixel covers: its level of detail is the exponent of
    // that float followed by the first 6 bits of its mantissa, so the weight between two levels follows the size
    // of a texel. The bias is added to it, in eighths of a level. The texels covered are the differences of the
    // coordinates in a quad of pixels, cut to 14 significant bits.
    const spv::Id v2i32_bits = b.makeVectorType(i32, 2);
    const spv::Id kept_bits = b.makeIntConstant(~0x3FF);
    spv::Id cut_coords = b.createBinOp(spv::OpBitwiseAnd, v2i32_bits, b.createUnaryOp(spv::OpBitcast, v2i32_bits, coords), b.makeCompositeConstant(v2i32_bits, { kept_bits, kept_bits }));
    cut_coords = b.createUnaryOp(spv::OpBitcast, v2f32, cut_coords);
    // The length of a difference is not the root of the squares: a Vita takes the longer side plus half of the shorter one
    // (measured on a floor in perspective, where both sides are long; along one axis it is that difference as it is)
    const auto texels_covered = [&](spv::Id difference) {
        const spv::Id sides = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450FAbs, { b.createBinOp(spv::OpFMul, v2f32, difference, size) });
        const spv::Id longer = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { b.createCompositeExtract(sides, f32, 0), b.createCompositeExtract(sides, f32, 1) });
        const spv::Id shorter = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMin, { b.createCompositeExtract(sides, f32, 0), b.createCompositeExtract(sides, f32, 1) });
        return b.createBinOp(spv::OpFAdd, f32, longer, b.createBinOp(spv::OpFMul, f32, shorter, b.makeFloatConstant(0.5f)));
    };
    const spv::Id across = texels_covered(b.createUnaryOp(spv::OpDPdx, v2f32, cut_coords));
    const spv::Id down = texels_covered(b.createUnaryOp(spv::OpDPdy, v2f32, cut_coords));
    const spv::Id texels_per_pixel = b.createBuiltinCall(f32, std_builtins, GLSLstd450FMax, { across, down });
    spv::Id vita_lod = b.createUnaryOp(spv::OpBitcast, i32, texels_per_pixel);
    vita_lod = b.createBinOp(spv::OpISub, i32, b.createBinOp(spv::OpShiftRightArithmetic, i32, vita_lod, b.makeIntConstant(17)), b.makeIntConstant(127 << 6));
    spv::Id lod_info = utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_lod_info + texture_index / 4) });
    lod_info = b.createBinOp(spv::OpShiftRightLogical, u32, b.createLoad(lod_info, spv::NoPrecision), b.makeUintConstant((texture_index % 4) * 8));
    const spv::Id has_vita_lod = b.createBinOp(spv::OpINotEqual, bool_type, b.createBinOp(spv::OpBitwiseAnd, u32, lod_info, b.makeUintConstant(0x80)), b.makeUintConstant(0));
    const spv::Id blends_levels = b.createBinOp(spv::OpINotEqual, bool_type, b.createBinOp(spv::OpBitwiseAnd, u32, lod_info, b.makeUintConstant(0x40)), b.makeUintConstant(0));
    spv::Id lod_bias = b.createUnaryOp(spv::OpBitcast, i32, b.createBinOp(spv::OpBitwiseAnd, u32, lod_info, b.makeUintConstant(0x3F)));
    lod_bias = b.createBinOp(spv::OpIMul, i32, b.createBinOp(spv::OpISub, i32, lod_bias, b.makeIntConstant(31)), b.makeIntConstant(8));
    vita_lod = b.createBinOp(spv::OpIAdd, i32, vita_lod, lod_bias);

    // a lod of 0 or less magnifies the texture
    const spv::Id lod_query = b.createOp(spv::OpImageQueryLod, v2f32, { tex, coords });
    // the level the sampler reaches, and the lod computed from the coordinates
    const spv::Id level = b.createCompositeExtract(lod_query, f32, 0);
    const spv::Id lod = b.createCompositeExtract(lod_query, f32, 1);
    const spv::Id magnified = b.createTriOp(spv::OpSelect, bool_type, has_vita_lod,
        b.createBinOp(spv::OpSLessThanEqual, bool_type, vita_lod, b.makeIntConstant(0)),
        b.createBinOp(spv::OpFOrdLessThanEqual, bool_type, lod, b.makeFloatConstant(0.0f)));
    const spv::Id unit_bit = b.createTriOp(spv::OpSelect, u32, magnified, b.makeUintConstant(1U << texture_index), b.makeUintConstant(1U << (texture_index + 16)));
    spv::Id bilinear_mask = utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_bilinear_mask) });
    bilinear_mask = b.createLoad(bilinear_mask, spv::NoPrecision);
    spv::Id emulate = b.createBinOp(spv::OpINotEqual, bool_type, b.createBinOp(spv::OpBitwiseAnd, u32, bilinear_mask, unit_bit), b.makeUintConstant(0));
    // only the first level is gathered: when the sampler starts at a higher one, the host filters. A texture
    // with the lod of the Vita is gathered when it is magnified, which is its first level (see filter_level for the others)
    emulate = b.createBinOp(spv::OpLogicalAnd, bool_type, emulate,
        b.createTriOp(spv::OpSelect, bool_type, has_vita_lod, magnified, b.createBinOp(spv::OpFOrdLessThanEqual, bool_type, level, b.makeFloatConstant(0.0f))));
    // the bit of a minified texture with several levels tells to round the blend of its levels instead
    spv::Id rounds_levels = b.createBinOp(spv::OpINotEqual, bool_type, b.createBinOp(spv::OpBitwiseAnd, u32, bilinear_mask, b.makeUintConstant(1U << (texture_index + 16))), b.makeUintConstant(0));
    rounds_levels = b.createBinOp(spv::OpLogicalAnd, bool_type, rounds_levels, blends_levels);

    spv::Id filters_levels = utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(FRAG_UNIFORM_level_filter_mask) });
    filters_levels = b.createBinOp(spv::OpINotEqual, bool_type, b.createBinOp(spv::OpBitwiseAnd, u32, b.createLoad(filters_levels, spv::NoPrecision), b.makeUintConstant(1U << texture_index)), b.makeUintConstant(0));

    const auto lerp_rounded = [&](spv::Id from, spv::Id to, spv::Id t) {
        const spv::Id value = b.createBuiltinCall(v4f32, std_builtins, GLSLstd450Fma, { b.createBinOp(spv::OpFSub, v4f32, to, from), t, from });
        return b.createBuiltinCall(v4f32, std_builtins, GLSLstd450Floor, { b.createBinOp(spv::OpFAdd, v4f32, value, splat4(0.5f)) });
    };
    // The texels of a level, filtered like those of the first one, as bytes. The coordinates lose a bit for each level,
    // and the four texels are sampled at their centers, where the filter of the host returns them as they are
    const auto filter_level = [&](spv::Id level) {
        const spv::Id last_level = b.createBinOp(spv::OpISub, i32, b.createUnaryOp(spv::OpImageQueryLevels, i32, image), b.makeIntConstant(1));
        level = b.createBuiltinCall(i32, std_builtins, GLSLstd450SClamp, { level, b.makeIntConstant(0), last_level });
        const spv::Id level_size = b.createUnaryOp(spv::OpConvertSToF, v2f32, b.createOp(spv::OpImageQuerySizeLod, v2i32, { image, level }));
        spv::Id level_position = b.createBinOp(spv::OpShiftRightArithmetic, v2i32, b.createUnaryOp(spv::OpConvertFToS, v2i32, position), b.createCompositeConstruct(v2i32, { level, level }));
        level_position = b.createUnaryOp(spv::OpConvertSToF, v2f32, level_position);
        const spv::Id between = b.createBinOp(spv::OpFSub, v2f32, b.createBinOp(spv::OpFMul, v2f32, level_position, splat2(1.0f / 64.0f)), splat2(0.5f));
        const spv::Id first_texel = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Floor, { between });
        const spv::Id weight = b.createBinOp(spv::OpFSub, v2f32, between, first_texel);
        // the sampler adds its bias to the lod it is given
        const spv::Id host_lod = b.createBinOp(spv::OpFSub, f32, b.createUnaryOp(spv::OpConvertSToF, f32, level), b.createBinOp(spv::OpFMul, f32, b.createUnaryOp(spv::OpConvertSToF, f32, lod_bias), b.makeFloatConstant(1.0f / 64.0f)));
        const auto texel = [&](float x, float y) {
            const spv::Id center = b.createBinOp(spv::OpFDiv, v2f32, b.createBinOp(spv::OpFAdd, v2f32, first_texel, b.makeCompositeConstant(v2f32, { b.makeFloatConstant(x + 0.5f), b.makeFloatConstant(y + 0.5f) })), level_size);
            const spv::Id color = b.createOp(spv::OpImageSampleExplicitLod, v4f32, { tex, center, spv::ImageOperandsLodMask, host_lod });
            return b.createBuiltinCall(v4f32, std_builtins, GLSLstd450RoundEven, { b.createBinOp(spv::OpFMul, v4f32, color, splat4(255.0f)) });
        };
        const spv::Id weight_x = b.createCompositeExtract(weight, f32, 0);
        const spv::Id weight_y = b.createCompositeExtract(weight, f32, 1);
        const spv::Id t_x = b.createCompositeConstruct(v4f32, { weight_x, weight_x, weight_x, weight_x });
        const spv::Id t_y = b.createCompositeConstruct(v4f32, { weight_y, weight_y, weight_y, weight_y });
        const spv::Id top = lerp_rounded(texel(0.0f, 0.0f), texel(1.0f, 0.0f), t_x);
        const spv::Id bottom = lerp_rounded(texel(0.0f, 1.0f), texel(1.0f, 1.0f), t_x);
        return lerp_rounded(top, bottom, t_y);
    };

    const spv::Id result = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, v4f32, "vita_filtered");
    spv::Builder::If cond_builder(emulate, spv::SelectionControlMaskNone, b);

    // position between the texel centers
    const spv::Id between = b.createBinOp(spv::OpFSub, v2f32, b.createBinOp(spv::OpFMul, v2f32, position, splat2(1.0f / 64.0f)), splat2(0.5f));
    const spv::Id first_texel = b.createBuiltinCall(v2f32, std_builtins, GLSLstd450Floor, { between });
    spv::Id weight = b.createBinOp(spv::OpFSub, v2f32, between, first_texel);
    // A texture whose size is not a power of two does not repeat for the filter: past the center of its last texel,
    // a Vita filters that texel with itself, and before the center of its first texel, with the last one.
    {
        const spv::Id v2bool = b.makeVectorType(bool_type, 2);
        const spv::Id int_size = b.createOp(spv::OpImageQuerySizeLod, v2i32, { image, b.makeIntConstant(0) });
        const spv::Id v2i_one = b.makeCompositeConstant(v2i32, { b.makeIntConstant(1), b.makeIntConstant(1) });
        const spv::Id v2i_zero = b.makeCompositeConstant(v2i32, { b.makeIntConstant(0), b.makeIntConstant(0) });
        const spv::Id last = b.createBinOp(spv::OpISub, v2i32, int_size, v2i_one);
        const spv::Id uneven = b.createBinOp(spv::OpINotEqual, v2bool, b.createBinOp(spv::OpBitwiseAnd, v2i32, int_size, last), v2i_zero);
        const spv::Id on_last = b.createBinOp(spv::OpIEqual, v2bool, b.createBinOp(spv::OpSMod, v2i32, b.createUnaryOp(spv::OpConvertFToS, v2i32, first_texel), int_size), last);
        const spv::Id before_edge = b.createBinOp(spv::OpFOrdLessThan, v2bool, weight, splat2(0.5f));
        const spv::Id alone = b.createBinOp(spv::OpLogicalAnd, v2bool, b.createBinOp(spv::OpLogicalAnd, v2bool, uneven, on_last), before_edge);
        weight = b.createTriOp(spv::OpSelect, v2f32, alone, splat2(0.0f), weight);
    }

    // gather the 2x2 texels around the corner between them, the sampler applies the address mode
    const spv::Id corner = b.createBinOp(spv::OpFDiv, v2f32, b.createBinOp(spv::OpFAdd, v2f32, first_texel, splat2(1.0f)), size);
    spv::Id gathered[4];
    for (int component = 0; component < 4; component++) {
        gathered[component] = b.createOp(spv::OpImageGather, v4f32, { tex, corner, b.makeIntConstant(component) });
        // the components as integers
        gathered[component] = b.createBuiltinCall(v4f32, std_builtins, GLSLstd450RoundEven, { b.createBinOp(spv::OpFMul, v4f32, gathered[component], splat4(255.0f)) });
    }
    // a gather returns the texels (0,1), (1,1), (1,0) and (0,0)
    const auto texel = [&](int gather_index) {
        std::vector<spv::Id> components(4);
        for (int component = 0; component < 4; component++)
            components[component] = b.createCompositeExtract(gathered[component], f32, gather_index);
        return b.createCompositeConstruct(v4f32, components);
    };
    // the sampler adds its bias to the lod it is given
    const auto sample_at_lod = [&](spv::Id lod_64ths) {
        const spv::Id host_lod = b.createBinOp(spv::OpFMul, f32, b.createUnaryOp(spv::OpConvertSToF, f32, b.createBinOp(spv::OpISub, i32, lod_64ths, lod_bias)), b.makeFloatConstant(1.0f / 64.0f));
        return b.createOp(spv::OpImageSampleExplicitLod, v4f32, { tex, snapped, spv::ImageOperandsLodMask, host_lod });
    };
    const spv::Id weight_x = b.createCompositeExtract(weight, f32, 0);
    const spv::Id weight_y = b.createCompositeExtract(weight, f32, 1);
    const spv::Id t_x = b.createCompositeConstruct(v4f32, { weight_x, weight_x, weight_x, weight_x });
    const spv::Id t_y = b.createCompositeConstruct(v4f32, { weight_y, weight_y, weight_y, weight_y });
    const spv::Id top = lerp_rounded(texel(3), texel(2), t_x);
    const spv::Id bottom = lerp_rounded(texel(0), texel(1), t_x);
    const spv::Id filtered = lerp_rounded(top, bottom, t_y);
    b.createStore(b.createBinOp(spv::OpFMul, v4f32, filtered, splat4(1.0f / 255.0f)), result);

    cond_builder.makeBeginElse();
    {
        spv::Builder::If lod_builder(has_vita_lod, spv::SelectionControlMaskNone, b);
        {
            spv::Builder::If filter_builder(filters_levels, spv::SelectionControlMaskNone, b);
            {
                // the two levels the lod is between, or the nearest one, are filtered here
                const spv::Id minified_lod = b.createBuiltinCall(i32, std_builtins, GLSLstd450SMax, { vita_lod, b.makeIntConstant(0) });
                const spv::Id level_lod = b.createTriOp(spv::OpSelect, i32, blends_levels, minified_lod, b.createBinOp(spv::OpIAdd, i32, minified_lod, b.makeIntConstant(32)));
                const spv::Id first_level = b.createBinOp(spv::OpShiftRightArithmetic, i32, level_lod, b.makeIntConstant(6));
                const spv::Id weight_bits = b.createTriOp(spv::OpSelect, i32, blends_levels, b.createBinOp(spv::OpBitwiseAnd, i32, minified_lod, b.makeIntConstant(63)), b.makeIntConstant(0));
                const spv::Id near_level = filter_level(first_level);
                b.createStore(b.createBinOp(spv::OpFMul, v4f32, near_level, splat4(1.0f / 255.0f)), result);
                spv::Builder::If blend_builder(b.createBinOp(spv::OpINotEqual, bool_type, weight_bits, b.makeIntConstant(0)), spv::SelectionControlMaskNone, b);
                const spv::Id far_level = filter_level(b.createBinOp(spv::OpIAdd, i32, first_level, b.makeIntConstant(1)));
                const spv::Id level_weight = b.createBinOp(spv::OpFMul, f32, b.createUnaryOp(spv::OpConvertSToF, f32, weight_bits), b.makeFloatConstant(1.0f / 64.0f));
                const spv::Id blended = lerp_rounded(near_level, far_level, b.createCompositeConstruct(v4f32, { level_weight, level_weight, level_weight, level_weight }));
                b.createStore(b.createBinOp(spv::OpFMul, v4f32, blended, splat4(1.0f / 255.0f)), result);
                blend_builder.makeEndIf();
            }
            filter_builder.makeBeginElse();
            spv::Builder::If round_builder(rounds_levels, spv::SelectionControlMaskNone, b);
            // the Vita rounds each of the two levels to 8 bits, then their blend, which has 6 bits of weight
            const spv::Id minified_lod = b.createBuiltinCall(i32, std_builtins, GLSLstd450SMax, { vita_lod, b.makeIntConstant(0) });
            const spv::Id first_level = b.createBinOp(spv::OpBitwiseAnd, i32, minified_lod, b.makeIntConstant(~63));
            spv::Id level_weight = b.createUnaryOp(spv::OpConvertSToF, f32, b.createBinOp(spv::OpBitwiseAnd, i32, minified_lod, b.makeIntConstant(63)));
            level_weight = b.createBinOp(spv::OpFMul, f32, level_weight, b.makeFloatConstant(1.0f / 64.0f));
            const auto as_bytes = [&](spv::Id color) {
                return b.createBuiltinCall(v4f32, std_builtins, GLSLstd450RoundEven, { b.createBinOp(spv::OpFMul, v4f32, color, splat4(255.0f)) });
            };
            const spv::Id near_level = as_bytes(sample_at_lod(first_level));
            const spv::Id far_level = as_bytes(sample_at_lod(b.createBinOp(spv::OpIAdd, i32, first_level, b.makeIntConstant(64))));
            const spv::Id blended = lerp_rounded(near_level, far_level, b.createCompositeConstruct(v4f32, { level_weight, level_weight, level_weight, level_weight }));
            b.createStore(b.createBinOp(spv::OpFMul, v4f32, blended, splat4(1.0f / 255.0f)), result);

            round_builder.makeBeginElse();
            // without the blend, the nearest level
            const spv::Id nearest_level = b.createBinOp(spv::OpBitwiseAnd, i32, b.createBinOp(spv::OpIAdd, i32, vita_lod, b.makeIntConstant(32)), b.makeIntConstant(~63));
            b.createStore(sample_at_lod(b.createTriOp(spv::OpSelect, i32, blends_levels, vita_lod, nearest_level)), result);
            round_builder.makeEndIf();
            filter_builder.makeEndIf();
        }
        lod_builder.makeBeginElse();
        b.createStore(host_sample(snapped, ddx, ddy), result);
        lod_builder.makeEndIf();
    }
    cond_builder.makeEndIf();

    return b.createLoad(result, spv::NoPrecision);
}

spv::Id shader::usse::USSETranslatorVisitor::do_fetch_texture(const spv::Id tex, int texture_index, const int dim, const Coord &coord, const DataType dest_type, const int lod_mode, const spv::Id extra1, const spv::Id extra2, const int gather4_comp) {
    auto coord_id = coord.first;

    if (coord.second != static_cast<int>(DataType::F32)) {
        coord_id = m_b.createOp(spv::OpVectorExtractDynamic, type_f32, { m_b.createLoad(coord_id, spv::NoPrecision), m_b.makeIntConstant(0) });
        coord_id = utils::unpack_one(m_b, m_util_funcs, m_features, coord_id, static_cast<DataType>(coord.second));

        // Shuffle if number of components is larger than 2
        if (m_b.getNumComponents(coord_id) > 2) {
            coord_id = m_b.createOp(spv::OpVectorShuffle, type_f32_v[2], { { true, coord_id }, { true, coord_id }, { false, 0 }, { false, 1 } });
        }
    }

    if (m_b.isPointer(coord_id)) {
        coord_id = m_b.createLoad(coord_id, spv::NoPrecision);
    }

    assert(m_b.getTypeClass(m_b.getContainedTypeId(m_b.getTypeId(coord_id))) == spv::OpTypeFloat);

    // the texture viewport is only useful for surfaces and they are never cubes
    // also for the time being ignore sampleProj ops
    if (m_features.use_texture_viewport && dim == 2) {
        // coord = coord * viewport_ratio + viewport_offset
        spv::Id viewport_ratio = utils::create_access_chain(m_b, spv::StorageClassUniform, m_spirv_params.render_info_id, { m_b.makeIntConstant(m_spirv_params.viewport_ratio_id), m_b.makeIntConstant(texture_index) });
        viewport_ratio = m_b.createLoad(viewport_ratio, spv::NoPrecision);
        spv::Id viewport_offset = utils::create_access_chain(m_b, spv::StorageClassUniform, m_spirv_params.render_info_id, { m_b.makeIntConstant(m_spirv_params.viewport_offset_id), m_b.makeIntConstant(texture_index) });
        viewport_offset = m_b.createLoad(viewport_offset, spv::NoPrecision);

        if (extra1 != spv::NoResult || lod_mode != 4) {
            // only keep the first two coordinates (x,y)
            coord_id = m_b.createOp(spv::OpVectorShuffle, type_f32_v[2], { { true, coord_id }, { true, coord_id }, { false, 0 }, { false, 1 } });
            coord_id = m_b.createBuiltinCall(m_b.getTypeId(coord_id), std_builtins, GLSLstd450Fma, { coord_id, viewport_ratio, viewport_offset });
        } else {
            // extract the x,y and proj coordinate
            spv::Id coord_xy = m_b.createOp(spv::OpVectorShuffle, type_f32_v[2], { { true, coord_id }, { true, coord_id }, { false, 0 }, { false, 1 } });
            spv::Id third_comp = m_b.createBinOp(spv::OpVectorExtractDynamic, type_f32, coord_id, m_b.makeIntConstant(2));
            third_comp = m_b.createCompositeConstruct(type_f32_v[2], { third_comp, third_comp });

            // multiply the offset by the third component
            viewport_offset = m_b.createBinOp(spv::OpFMul, type_f32_v[2], viewport_offset, third_comp);

            // do the fma
            coord_xy = m_b.createBuiltinCall(m_b.getTypeId(coord_xy), std_builtins, GLSLstd450Fma, { coord_xy, viewport_ratio, viewport_offset });

            // add back the proj component
            coord_id = m_b.createOp(spv::OpVectorShuffle, type_f32_v[3], { { true, coord_xy }, { true, coord_id }, { false, 0 }, { false, 1 }, { false, 4 } });
        }
    }

    spv::Id image_sample = spv::NoResult;
    spv::Op op;
    std::vector<spv::Id> params = { tex, coord_id };
    if (gather4_comp != -1) {
        // The gpx support gather with a grad but I don't think this is possible with spirV
        op = spv::OpImageGather;
        params.push_back(m_b.makeIntConstant(gather4_comp));
    } else if (extra1 == spv::NoResult) {
        if (lod_mode == 4)
            op = spv::OpImageSampleProjImplicitLod;
        else
            op = spv::OpImageSampleImplicitLod;
    } else {
        op = spv::OpImageSampleExplicitLod;
        switch (lod_mode) {
        case 1:
            op = spv::OpImageSampleImplicitLod;
            params.push_back(spv::ImageOperandsBiasMask);
            params.push_back(extra1);
            break;
        case 2:
            params.push_back(spv::ImageOperandsLodMask);
            params.push_back(extra1);
            break;
        case 3:
            params.push_back(spv::ImageOperandsGradMask);
            params.push_back(extra1);
            params.push_back(extra2);
            break;
        default:
            break;
        }
    }

    const auto host_sample = [&]() {
        return m_b.createOp(op, type_f32_v[4], params);
    };
    // with high accuracy, the 2D textures sampled with their lod in a fragment shader are sampled and filtered as the Vita does,
    // the masks it reads are in the fragment uniforms only. It queries the lod, which GLSL ES cannot (see use_surface_lod)
    const bool like_vita = m_features.emulate_vita_precision && m_program.is_fragment() && m_spirv_params.use_surface_lod && dim == 2 && op == spv::OpImageSampleImplicitLod && params.size() == 2 && !is_integer_data_type(dest_type);
    const auto sample = [&]() {
        if (!like_vita)
            return host_sample();
        return sample_like_vita(m_b, std_builtins, m_spirv_params, tex, coord_id, texture_index, [&](spv::Id coords, spv::Id ddx, spv::Id ddy) {
            return m_b.createOp(spv::OpImageSampleExplicitLod, type_f32_v[4], { tex, coords, spv::ImageOperandsGradMask, ddx, ddy });
        });
    };

    if (m_spirv_params.use_surface_lod && dim == 2 && op == spv::OpImageSampleImplicitLod && params.size() == 2) {
        const spv::Id u32 = m_b.makeUintType(32);
        spv::Id surface_mask = utils::create_access_chain(m_b, spv::StorageClassUniform, m_spirv_params.render_info_id, { m_b.makeIntConstant(FRAG_UNIFORM_surface_mask) });
        surface_mask = m_b.createBinOp(spv::OpBitwiseAnd, u32, m_b.createLoad(surface_mask, spv::NoPrecision), m_b.makeUintConstant(1U << texture_index));
        const spv::Id is_surface = m_b.createBinOp(spv::OpINotEqual, m_b.makeBoolType(), surface_mask, m_b.makeUintConstant(0));

        const spv::Id result = m_b.createVariable(spv::NoPrecision, spv::StorageClassFunction, type_f32_v[4], "surface_sample");
        spv::Builder::If cond_builder(is_surface, spv::SelectionControlMaskNone, m_b);

        spv::Id coord_xy = coord_id;
        if (m_b.getNumComponents(coord_xy) > 2)
            coord_xy = m_b.createOp(spv::OpVectorShuffle, type_f32_v[2], { { true, coord_xy }, { true, coord_xy }, { false, 0 }, { false, 1 } });
        surface_sample_count[texture_index]++;
        if (!surface_filter_vars[texture_index])
            surface_filter_vars[texture_index] = m_b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, m_b.makeBoolType(), fmt::format("surface_filter_{}", texture_index).c_str());
        const spv::Id is_filter = m_b.createLoad(surface_filter_vars[texture_index], spv::NoPrecision);
        m_b.createStore(sample_upscaled_surface(m_b, std_builtins, m_spirv_params, tex, coord_xy, is_filter), result);

        cond_builder.makeBeginElse();
        m_b.createStore(sample(), result);
        cond_builder.makeEndIf();

        image_sample = m_b.createLoad(result, spv::NoPrecision);
    } else {
        image_sample = sample();
    }

    // the halves of a fragment shader are relaxed after the low byte of a 16 bit texel is taken (to_low_byte_if_16bit),
    // which needs all the bits the host samples
    const bool low_byte_follows = m_program.is_fragment() && dest_type == DataType::F16;
    if (get_data_type_size(dest_type) < 4 && dest_type != DataType::UINT16 && dest_type != DataType::INT16 && !low_byte_follows)
        m_b.setPrecision(image_sample, spv::DecorationRelaxedPrecision);

    if (is_integer_data_type(dest_type))
        image_sample = utils::convert_to_int(m_b, m_util_funcs, image_sample, dest_type, true);

    return image_sample;
}

spv::Id shader::usse::USSETranslatorVisitor::to_low_byte_if_16bit(spv::Id sample, const int texture_index) {
    // A Vita samples a U16 or S16 texture into halves as the low byte of the texel, read as a U8 or S8.
    // The format is only known at draw time, so the fragment uniforms say which units hold one.
    // the vertex uniforms have no such mask
    if (!m_program.is_fragment())
        return sample;

    const spv::Id u32 = m_b.makeUintType(32);
    const spv::Id i32 = m_b.makeIntType(32);
    const spv::Id i32_v4 = m_b.makeVectorType(i32, 4);
    const spv::Id bool_type = m_b.makeBoolType();

    const spv::Id mask = m_b.createLoad(utils::create_access_chain(m_b, spv::StorageClassUniform, m_spirv_params.render_info_id, { m_b.makeIntConstant(FRAG_UNIFORM_low_byte_mask) }), spv::NoPrecision);
    const auto has_bit = [&](uint32_t bit) {
        return m_b.createBinOp(spv::OpINotEqual, bool_type, m_b.createBinOp(spv::OpBitwiseAnd, u32, mask, m_b.makeUintConstant(bit)), m_b.makeUintConstant(0));
    };
    const auto splat = [&](spv::Id type, spv::Id value) {
        return m_b.makeCompositeConstant(type, { value, value, value, value });
    };

    const spv::Id result = m_b.createVariable(spv::NoPrecision, spv::StorageClassFunction, type_f32_v[4], "low_byte_sample");
    m_b.createStore(sample, result);

    spv::Builder::If is_16bit(has_bit(1U << texture_index), spv::SelectionControlMaskNone, m_b);
    {
        spv::Builder::If is_signed(has_bit(0x10000U << texture_index), spv::SelectionControlMaskNone, m_b);
        {
            // a constant 1 of the swizzle stays 1
            spv::Id value = m_b.createBinOp(spv::OpFMul, type_f32_v[4], sample, splat(type_f32_v[4], m_b.makeFloatConstant(32767.0f)));
            value = m_b.createUnaryOp(spv::OpConvertFToS, i32_v4, m_b.createBuiltinCall(type_f32_v[4], std_builtins, GLSLstd450Round, { value }));
            value = m_b.createTriOp(spv::OpBitFieldSExtract, i32_v4, value, m_b.makeIntConstant(0), m_b.makeIntConstant(8));
            value = m_b.createUnaryOp(spv::OpConvertSToF, type_f32_v[4], value);
            value = m_b.createBinOp(spv::OpFMul, type_f32_v[4], value, splat(type_f32_v[4], m_b.makeFloatConstant(1.0f / 127.0f)));
            value = m_b.createBuiltinCall(type_f32_v[4], std_builtins, GLSLstd450FMax, { value, splat(type_f32_v[4], m_b.makeFloatConstant(-1.0f)) });
            const spv::Id one = splat(type_f32_v[4], m_b.makeFloatConstant(1.0f));
            const spv::Id is_one = m_b.createBinOp(spv::OpFOrdEqual, m_b.makeVectorType(bool_type, 4), sample, one);
            m_b.createStore(m_b.createTriOp(spv::OpSelect, type_f32_v[4], is_one, one, value), result);
        }
        is_signed.makeBeginElse();
        {
            // 0 and a constant 1 of the swizzle map to themselves
            spv::Id value = m_b.createBinOp(spv::OpFMul, type_f32_v[4], sample, splat(type_f32_v[4], m_b.makeFloatConstant(65535.0f)));
            value = m_b.createUnaryOp(spv::OpConvertFToS, i32_v4, m_b.createBuiltinCall(type_f32_v[4], std_builtins, GLSLstd450Round, { value }));
            value = m_b.createBinOp(spv::OpBitwiseAnd, i32_v4, value, splat(i32_v4, m_b.makeIntConstant(0xFF)));
            value = m_b.createUnaryOp(spv::OpConvertSToF, type_f32_v[4], value);
            value = m_b.createBinOp(spv::OpFMul, type_f32_v[4], value, splat(type_f32_v[4], m_b.makeFloatConstant(1.0f / 255.0f)));
            m_b.createStore(value, result);
        }
        is_signed.makeEndIf();
    }
    is_16bit.makeEndIf();

    return m_b.setPrecision(m_b.createLoad(result, spv::NoPrecision), spv::DecorationRelaxedPrecision);
}

void shader::usse::USSETranslatorVisitor::do_texture_queries(const NonDependentTextureQueryCallInfos &texture_queries) {
    Operand store_op;
    store_op.bank = RegisterBank::PRIMATTR;
    store_op.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;

    for (auto &texture_query : texture_queries) {
        store_op.type = static_cast<DataType>(texture_query.store_type);
        if (store_op.type == DataType::UNK) {
            // get the type from the hint
            store_op.type = texture_query.component_type;
        }

        bool proj = (texture_query.prod_pos >= 0);
        shader::usse::Coord coord_inst = texture_query.coord;

        if (texture_query.prod_pos >= 0) {
            spv::Id texture_coord = m_b.isPointer(texture_query.coord.first) ? m_b.createLoad(texture_query.coord.first, spv::NoPrecision) : texture_query.coord.first;
            coord_inst.first = m_b.createOp(spv::OpVectorShuffle, type_f32_v[3], { { true, texture_coord }, { true, texture_coord }, { false, 0 }, { false, 1 }, { false, static_cast<uint32_t>(texture_query.prod_pos) } });
            proj = true;
        }

        spv::Id fetch_result = do_fetch_texture(m_b.createLoad(texture_query.sampler, spv::NoPrecision), texture_query.sampler_index, texture_query.dim, coord_inst, store_op.type, proj ? 4 : 0, 0);
        if (store_op.type == DataType::F16)
            fetch_result = to_low_byte_if_16bit(fetch_result, texture_query.sampler_index);

        store_op.num = texture_query.dest_offset;

        const Imm4 mask = (1U << texture_query.component_count) - 1;

        store(store_op, fetch_result, mask);
    }
}

bool USSETranslatorVisitor::smp(
    ExtPredicate pred,
    Imm1 skipinv,
    Imm1 nosched,
    Imm1 syncstart,
    Imm1 minpack,
    Imm1 src0_ext,
    Imm1 src1_ext,
    Imm1 src2_ext,
    Imm2 fconv_type,
    Imm2 mask_count,
    Imm2 dim,
    Imm2 lod_mode,
    bool dest_use_pa,
    Imm2 sb_mode,
    Imm2 src0_type,
    Imm1 src0_bank,
    Imm2 drc_sel,
    Imm2 src1_bank,
    Imm2 src2_bank,
    Imm7 dest_n,
    Imm7 src0_n,
    Imm7 src1_n,
    Imm7 src2_n) {
    // Decode src0
    Instruction inst;
    inst.opr.src0 = decode_src0(inst.opr.src0, src0_n, src0_bank, src0_ext, true, 8, m_second_program);
    inst.opr.src0.type = (src0_type == 0) ? DataType::F32 : ((src0_type == 1) ? DataType::F16 : DataType::C10);

    inst.opr.src1 = decode_src12(inst.opr.src1, src1_n, src1_bank, src1_ext, true, 8, m_second_program);

    inst.opr.src1.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;
    inst.opr.src0.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;
    inst.opr.dest.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;

    bool is_texture_buffer_load = false;
    // only used for a load using the texture buffer
    spv::Id texture_index = 0;
    if (!m_spirv_params.samplers.contains(inst.opr.src1.num)) {
        if (m_spirv_params.texture_buffer_sa_offset == -1) {
            LOG_ERROR("Can't get the sampler (sampler doesn't exist!)");
            return true;
        }

        if (sb_mode != 0 || lod_mode != 2) {
            LOG_ERROR("Unhandled load using texture buffer with sb mode {} and lod mode {}", sb_mode, lod_mode);
            return true;
        }

        is_texture_buffer_load = true;
        inst.opr.src1.type = DataType::INT32;
        texture_index = load(inst.opr.src1, 0b1);
    }

    // if this is a texture buffer load, just attribute the first available sampler to it
    const SamplerInfo &sampler = is_texture_buffer_load ? m_spirv_params.samplers.begin()->second : m_spirv_params.samplers.at(inst.opr.src1.num);

    constexpr DataType tb_dest_fmt[] = {
        DataType::UNK, // The texel stays in the texture's integral format, packed.
        DataType::UNK, // Never seen in any shader, meaning unknown. Falling back to the sampler type.
        DataType::F16,
        DataType::F32
    };

    // Decode dest
    inst.opr.dest.bank = (dest_use_pa) ? RegisterBank::PRIMATTR : RegisterBank::TEMP;
    if (dest_use_pa && m_second_program)
        // PA can't be used in the secondary program
        inst.opr.dest.bank = RegisterBank::SECATTR;
    inst.opr.dest.num = dest_n;
    inst.opr.dest.type = tb_dest_fmt[fconv_type];

    if (inst.opr.dest.type == DataType::UNK)
        inst.opr.dest.type = sampler.component_type;

    // Base 0, turn it to base 1
    dim += 1;

    spv::Id coord_mask = 0b0011;
    if (dim == 3) {
        coord_mask = 0b0111;
    } else if (dim == 1) {
        coord_mask = 0b0001;
    }

    std::string additional_info;
    switch (sb_mode) {
    case 1:
        additional_info = ".gather4";
        break;
    case 2:
        additional_info = ".info";
        break;
    case 3:
        additional_info = ".gather4.uv";
        break;
    default:
        additional_info.clear();
    }

    LOG_DISASM("{:016x}: {}SMP{}d.{}.{}{} {} {} {} {}", m_instr, disasm::e_predicate_str(pred), dim, disasm::data_type_str(inst.opr.dest.type), disasm::data_type_str(inst.opr.src0.type), additional_info,
        disasm::operand_to_str(inst.opr.dest, 0b0001), disasm::operand_to_str(inst.opr.src0, coord_mask), disasm::operand_to_str(inst.opr.src1, 0b0000), (lod_mode == 0) ? "" : disasm::operand_to_str(inst.opr.src2, 0b0001));

    m_b.setDebugSourceLocation(m_recompiler.cur_pc, nullptr);

    // Generate simple stuff
    // Load the coord
    spv::Id coords = load(inst.opr.src0, coord_mask);

    if (coords == spv::NoResult) {
        LOG_ERROR("Coord not loaded");
        return false;
    }

    if (dim == 1) {
        // It should be a line, so Y should be zero. There are only two dimensions texture, so this is a guess (seems concise)
        coords = m_b.createCompositeConstruct(m_b.makeVectorType(m_b.makeFloatType(32), 2), { coords, m_b.makeFloatConstant(0.0f) });
        dim = 2;
    }

    spv::Id image_sampler = m_b.createLoad(sampler.id, spv::NoPrecision);

    if (sb_mode == 2) {
        if (lod_mode != 0)
            LOG_WARN("SMP info with non-zero lod mode is not implemented");

        const spv::Id v4u32 = m_b.makeVectorType(type_ui32, 4);

        // query info
        const spv::Id query_lod = m_b.createOp(spv::OpImageQueryLod, type_f32_v[2], { image_sampler, coords });
        const spv::Id lod = m_b.createBinOp(spv::OpVectorExtractDynamic, type_f32, query_lod, m_b.makeIntConstant(0));

        // xy are the uv coefficients
        spv::Id uv = get_uv_coeffs(m_b, std_builtins, image_sampler, coords, lod);
        // z is the trilinear fraction, w the LOD
        spv::Id tri_frac = m_b.createBuiltinCall(type_f32, std_builtins, GLSLstd450Fract, { lod });
        m_b.setPrecision(tri_frac, spv::DecorationRelaxedPrecision);
        const spv::Id lod_level = m_b.createUnaryOp(spv::OpConvertFToU, type_ui32, lod);
        m_b.setPrecision(lod_level, spv::DecorationRelaxedPrecision);

        // the result is stored as a vector of uint8, we must convert it
        uv = utils::convert_to_int(m_b, m_util_funcs, uv, DataType::UINT8, true);
        tri_frac = utils::convert_to_int(m_b, m_util_funcs, tri_frac, DataType::UINT8, true);

        const spv::Id u = m_b.createBinOp(spv::OpVectorExtractDynamic, type_ui32, uv, m_b.makeIntConstant(0));
        const spv::Id v = m_b.createBinOp(spv::OpVectorExtractDynamic, type_ui32, uv, m_b.makeIntConstant(1));

        const spv::Id result = m_b.createCompositeConstruct(v4u32, { u, v, tri_frac, lod_level });
        inst.opr.dest.type = DataType::UINT8;
        store(inst.opr.dest, result, 0b1111);
    } else {
        // Either LOD number or ddx
        spv::Id extra1 = spv::NoResult;
        // ddy
        spv::Id extra2 = spv::NoResult;

        // LOD mode: none, bias, replace, gradient
        if (lod_mode != 0) {
            inst.opr.src2 = decode_src12(inst.opr.src2, src2_n, src2_bank, src2_ext, true, 8, m_second_program);
            inst.opr.src2.type = inst.opr.src0.type;

            switch (lod_mode) {
            case 1:
            case 2:
                extra1 = load(inst.opr.src2, 0b1);
                break;

            case 3:
                switch (dim) {
                case 2:
                    extra1 = load(inst.opr.src2, 0b0011);
                    extra2 = load(inst.opr.src2, 0b1100);
                    break;
                case 3:
                    extra1 = load(inst.opr.src2, 0b0111);
                    extra2 = load(inst.opr.src2, 0b0111, 1);
                }
                break;

            default:
                break;
            }
        }

        if (is_texture_buffer_load) {
            // maybe put this in a function instead

            // do a big switch with all the different textures:
            // switch(texture_idx) {
            // case 0:
            //   dest = texture(texture0, pos);
            //   break;
            // case 1:
            //   dest = texture(texture1, pos);
            //   break;
            // ....

            std::vector<const SamplerInfo *> samplers;
            std::vector<int> sampler_indices;
            std::vector<int> index_to_segment;
            constexpr int sa_count = 32 * 4;
            // if dim is 2, do not look for cubes and if dim is 3, only look for cubes
            const bool request_cube = dim == 3;
            for (auto &smp : m_spirv_params.samplers) {
                if (smp.first < sa_count)
                    continue;

                if (request_cube != smp.second.is_cube)
                    continue;

                samplers.push_back(&smp.second);
                index_to_segment.push_back(sampler_indices.size());
                sampler_indices.push_back(smp.first - sa_count);
            }

            std::vector<spv::Block *> segment_blocks;
            m_b.makeSwitch(texture_index, spv::SelectionControlMaskNone, samplers.size(), sampler_indices, index_to_segment, -1, segment_blocks);
            for (size_t s = 0; s < samplers.size(); s++) {
                const SamplerInfo *smp = samplers[s];

                m_b.nextSwitchSegment(segment_blocks, s);
                if (tb_dest_fmt[fconv_type] == DataType::UNK)
                    inst.opr.dest.type = smp->component_type;

                spv::Id result = do_fetch_texture(m_b.createLoad(smp->id, spv::NoPrecision), smp->index, dim, { coords, static_cast<int>(DataType::F32) }, inst.opr.dest.type, lod_mode, extra1);
                if (inst.opr.dest.type == DataType::F16)
                    result = to_low_byte_if_16bit(result, smp->index);
                const Imm4 dest_mask = (1U << smp->component_count) - 1;
                store(inst.opr.dest, result, dest_mask);

                m_b.addSwitchBreak(true);
            }
            m_b.endSwitch(segment_blocks);
        } else if (sb_mode == 0) {
            spv::Id result = do_fetch_texture(image_sampler, sampler.index, dim, { coords, static_cast<int>(DataType::F32) }, inst.opr.dest.type, lod_mode, extra1, extra2);
            if (inst.opr.dest.type == DataType::F16)
                result = to_low_byte_if_16bit(result, sampler.index);
            const Imm4 dest_mask = (1U << sampler.component_count) - 1;
            store(inst.opr.dest, result, dest_mask);
        } else {
            // sb_mode = 1 or 3 : gather 4 (+ uv if sb_mode = 3)
            // first gather all components
            std::vector<spv::Id> g4_comps;
            g4_comps.reserve(sampler.component_count);
            for (int comp = 0; comp < sampler.component_count; comp++) {
                g4_comps.push_back(do_fetch_texture(image_sampler, sampler.index, dim, { coords, static_cast<int>(DataType::F32) }, inst.opr.dest.type, lod_mode, extra1, extra2, comp));
            }

            if (sampler.component_count == 1) {
                // easy, no need to do all this reordering
                store(inst.opr.dest, g4_comps[0], 0b1111);
                inst.opr.dest.num += get_data_type_size(inst.opr.dest.type);
            } else {
                if (sampler.component_count == 3)
                    LOG_ERROR("Sampler is not supposed to have 3 components");

                // we have the values in the following layout x1 x2 ... y1 y2 ...
                // we want to store them with the layout x1 x2 x3 ... y1 y2 y3 ...
                const spv::Id comp_type = utils::unwrap_type(m_b, m_b.getTypeId(g4_comps[0]));

                std::vector<spv::Id> comps_alone;
                for (int pixel = 0; pixel < 4; pixel++) {
                    for (int comp = 0; comp < sampler.component_count; comp++) {
                        comps_alone.push_back(m_b.createBinOp(spv::OpVectorExtractDynamic, comp_type, g4_comps[comp], m_b.makeIntConstant(pixel)));
                    }
                }

                for (size_t idx = 0; idx < comps_alone.size(); idx += 4) {
                    // pack them by 4 so each pack size is a multiple of 32 bits
                    const spv::Id comp_packed = m_b.createCompositeConstruct(m_b.getTypeId(g4_comps[0]), { comps_alone[idx], comps_alone[idx + 1], comps_alone[idx + 2], comps_alone[idx + 3] });
                    store(inst.opr.dest, comp_packed, 0b1111);

                    inst.opr.dest.num += get_data_type_size(inst.opr.dest.type);
                }
            }

            if (sb_mode == 3) {
                // compute and save bilinear coefficients
                const spv::Id uv = get_uv_coeffs(m_b, std_builtins, image_sampler, coords);
                // the pixels returned by gather4 are in the following order : (0,1) (1,1) (1,0) (0,0)
                // so at the end we want (1-u)v uv u(1-v) (1-u)(1-v)
                // however, looking at the generated shader code in some games, it looks like the coefficients are
                // expected to be in this order but reversed...
                const spv::Id one = m_b.makeFloatConstant(1.0);
                const spv::Id u = m_b.createBinOp(spv::OpVectorExtractDynamic, type_f32, uv, m_b.makeIntConstant(0));
                const spv::Id v = m_b.createBinOp(spv::OpVectorExtractDynamic, type_f32, uv, m_b.makeIntConstant(1));

                const spv::Id onemu = m_b.createBinOp(spv::OpFSub, type_f32, one, u);
                m_b.setPrecision(onemu, spv::DecorationRelaxedPrecision);
                const spv::Id onemv = m_b.createBinOp(spv::OpFSub, type_f32, one, v);
                m_b.setPrecision(onemv, spv::DecorationRelaxedPrecision);

                // (1-u) u
                const spv::Id x_coeffs = m_b.createCompositeConstruct(type_f32_v[2], { onemu, u });
                // (1-u)v uv
                const spv::Id comp1 = m_b.createBinOp(spv::OpVectorTimesScalar, type_f32_v[2], x_coeffs, v);
                m_b.setPrecision(comp1, spv::DecorationRelaxedPrecision);
                // (1-u)(1-v) u(1-v)
                const spv::Id comp2 = m_b.createBinOp(spv::OpVectorTimesScalar, type_f32_v[2], x_coeffs, onemv);
                m_b.setPrecision(comp2, spv::DecorationRelaxedPrecision);
                // (1-u)v uv u(1-v) (1-u)(1-v) in reversed order
                const spv::Id coeffs = m_b.createOp(spv::OpVectorShuffle, type_f32_v[4], { { true, comp1 }, { true, comp2 }, { false, 2 }, { false, 3 }, { false, 1 }, { false, 0 } });

                // bilinear coeffs are stored as float16
                inst.opr.dest.type = DataType::F16;
                store(inst.opr.dest, coeffs, 0b1111);
            }
        }
    }

    return true;
}

void USSETranslatorVisitor::finalize_surface_filters() {
    if (!surface_filter_init_block)
        return;

    spv::Block *const last_build_point = m_b.getBuildPoint();
    m_b.setBuildPoint(surface_filter_init_block);
    for (size_t i = 0; i < surface_filter_vars.size(); i++) {
        if (surface_filter_vars[i])
            m_b.createStore(m_b.makeBoolConstant(surface_sample_count[i] > 1), surface_filter_vars[i]);
    }
    m_b.leaveFunction();
    m_b.setBuildPoint(last_build_point);
}

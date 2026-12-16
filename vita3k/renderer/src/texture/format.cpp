// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// Copyright (c) 2009 Benjamin Dobell, Glass Echidna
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

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/functions.h>
#include <util/log.h>

namespace renderer::texture {

void remove_unused_filters(SceGxmTexture &texture) {
    switch (gxm::get_base_format(gxm::get_format(texture))) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
        texture.mag_filter = SCE_GXM_TEXTURE_FILTER_POINT;
        // A linear strided texture has a part of its stride there
        if (texture.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
            texture.min_filter = SCE_GXM_TEXTURE_FILTER_POINT;
            texture.mip_filter = SCE_GXM_TEXTURE_MIP_FILTER_DISABLED;
        }
        break;
    default:
        break;
    }
}

SceGxmTextureBaseFormat get_matching_decompressed_format(SceGxmTextureBaseFormat fmt) {
    switch (fmt) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return SCE_GXM_TEXTURE_BASE_FORMAT_U8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return SCE_GXM_TEXTURE_BASE_FORMAT_S8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return SCE_GXM_TEXTURE_BASE_FORMAT_U8U8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return SCE_GXM_TEXTURE_BASE_FORMAT_S8S8;
    default:
        return SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
    }
}

bool is_astc_format(SceGxmTextureBaseFormat base_format) {
    const uint32_t fmt = static_cast<uint32_t>(base_format);
    return fmt >= static_cast<uint32_t>(SCE_GXM_TEXTURE_BASE_FORMAT_ASTC4x4)
        && fmt <= static_cast<uint32_t>(SCE_GXM_TEXTURE_BASE_FORMAT_ASTC12x12);
}

void convert_x8u24_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format) {
    const SceGxmTextureSwizzle2ModeAlt swizzle = static_cast<SceGxmTextureSwizzle2ModeAlt>(format & SCE_GXM_TEXTURE_SWIZZLE_MASK);
    // is the depth in the upper or lower 24 bits of the data?
    int shift_amount = (swizzle == SCE_GXM_TEXTURE_SWIZZLE2_DS) ? 8 : 0;
    auto dst = static_cast<float *>(dest);
    auto src = static_cast<const uint32_t *>(data);

    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t col = 0; col < width; ++col) {
            const uint32_t src_value = src[row * width + col];
            const uint32_t d24 = (src_value >> shift_amount) & ((1U << 24) - 1);
            dst[row * width + col] = static_cast<float>(d24) / ((1U << 24) - 1);
        }
    }
}

void convert_U8U3U3U2_to_U8U8U8U8(void *dest, const void *data, const uint32_t width, const uint32_t height) {
    auto dst = static_cast<uint32_t *>(dest);
    auto src = static_cast<const uint16_t *>(data);

    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t col = 0; col < width; ++col) {
            const uint32_t src_value = src[row * width + col];

            const uint8_t alpha = (src_value & 0xFF00) >> 8;
            const uint8_t red = (src_value & 0x00E0) >> 5;
            const uint8_t green = (src_value & 0x001C) >> 2;
            const uint8_t blue = (src_value & 0x0003);

            const uint32_t value = (alpha << 24) | (blue << 22) | (blue << 20) | (blue << 18) | (blue << 16) | (green << 13) | (green << 10) | ((green & 0b110) << 7) | (red << 5) | (red << 2) | (red >> 1);

            dst[row * width + col] = value;
        }
    }
}

void set_bilinear_bits(uint32_t &bilinear_mask, uint32_t &level_filter_mask, const size_t index, const SceGxmTexture &texture, const SceGxmTextureBaseFormat base_format, const bool host_lod) {
    const uint32_t bit = 1U << index;
    bilinear_mask &= ~(bit | (bit << 16));
    level_filter_mask &= ~bit;

    // a gamma texture is stored as sRGB, which the sampler decodes: its values are not the 8 bits the shader filters
    if (texture.gamma_mode)
        return;
    // the sampler picks the magnifying or minifying filter with the lod after its minimum, which the shader doesn't have
    if (texture.true_lod_min() > 0)
        return;

    // the shader filters with the precision of 8-bit components
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        break;
    default:
        return;
    }

    const auto is_linear = [](uint32_t filter) {
        return filter == SCE_GXM_TEXTURE_FILTER_LINEAR || filter == SCE_GXM_TEXTURE_FILTER_MIPMAP_LINEAR;
    };
    if (is_linear(texture.mag_filter))
        bilinear_mask |= bit;
    // linear strided textures use the mag filter as the min filter too
    const uint32_t min_filter = (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) ? texture.mag_filter : texture.min_filter;
    // With several levels, the shader rounds their blend when it picks them (see set_lod_bits), and filters their
    // texels when the minifying filter is linear
    if (texture.true_mip_count() == 1 ? is_linear(min_filter) : !host_lod)
        bilinear_mask |= bit << 16;
    if (texture.true_mip_count() > 1 && !host_lod && is_linear(min_filter))
        level_filter_mask |= bit;
}

void set_lod_bits(uint32_t *lod_info, const size_t index, const SceGxmTexture &texture, const bool host_lod) {
    const uint32_t shift = (index % 4) * 8;
    uint32_t &word = lod_info[index / 4];
    word &= ~(0xFFU << shift);

    if (host_lod || texture.true_mip_count() == 1)
        return;

    uint32_t info = 0x80 | texture.lod_bias;
    if (texture.mip_filter)
        info |= 0x40;
    word |= info << shift;
}

SceGxmTextureSwizzle4Mode with_high_alpha(SceGxmTextureSwizzle4Mode order) {
    switch (order) {
    case SCE_GXM_TEXTURE_SWIZZLE4_RGBA:
        return SCE_GXM_TEXTURE_SWIZZLE4_ARGB;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA:
        return SCE_GXM_TEXTURE_SWIZZLE4_ABGR;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1:
        return SCE_GXM_TEXTURE_SWIZZLE4_1RGB;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1:
        return SCE_GXM_TEXTURE_SWIZZLE4_1BGR;
    default:
        return order;
    }
}

bool has_low_alpha(SceGxmTextureFormat format) {
    switch (gxm::get_base_format(format)) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10: {
        const auto order = static_cast<SceGxmTextureSwizzle4Mode>(format & SCE_GXM_TEXTURE_SWIZZLE_MASK);
        return with_high_alpha(order) != order;
    }
    default:
        return false;
    }
}

bool is_expanded_to_u8u8u8u8(const SceGxmTextureBaseFormat base_format) {
    return base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5;
}

SceGxmTextureFormat get_upload_format(const SceGxmTextureFormat format) {
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    if (!is_expanded_to_u8u8u8u8(base_format))
        return format;

    uint32_t swizzle = format & SCE_GXM_TEXTURE_SWIZZLE_MASK;
    // a U8U8U8U8 texel whose alpha is 1 has the same order of fields
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5)
        swizzle = (swizzle == SCE_GXM_TEXTURE_SWIZZLE3_RGB) ? SCE_GXM_TEXTURE_SWIZZLE4_1RGB : SCE_GXM_TEXTURE_SWIZZLE4_1BGR;
    else
        swizzle = with_high_alpha(static_cast<SceGxmTextureSwizzle4Mode>(swizzle));
    return static_cast<SceGxmTextureFormat>(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 | swizzle);
}

// How a Vita widens a field to 8 bits: its high bits are repeated in the low bits
static uint32_t expand_to_u8(uint32_t value, uint32_t bits) {
    uint32_t result = value << (8 - bits);
    for (uint32_t filled = bits; filled < 8; filled += bits)
        result |= result >> filled;
    return result & 0xFF;
}

void convert_to_u8u8u8u8(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format) {
    auto dst = static_cast<uint32_t *>(dest);
    auto src = static_cast<const uint16_t *>(data);

    // the width of each field, from the least significant one, the order of the bytes of the result
    const bool is_u5u6u5 = gxm::get_base_format(format) == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5;
    const uint32_t widths[4] = { 5, is_u5u6u5 ? 6U : 5U, 5, is_u5u6u5 ? 0U : 1U };
    const bool low_alpha = has_low_alpha(format);

    for (uint32_t i = 0; i < width * height; ++i) {
        uint32_t texel = low_alpha ? std::rotr(src[i], 1) : src[i];
        uint32_t value = 0;
        for (int field = 0; field < 4; field++) {
            const uint32_t bits = widths[field];
            // a missing field reads as 1, the swizzle of the U5U6U5 formats replaces it anyway
            const uint32_t channel = bits ? expand_to_u8(texel & ((1U << bits) - 1), bits) : 0xFF;
            value |= channel << (field * 8);
            texel >>= bits;
        }
        dst[i] = value;
    }
}

void convert_f11f11f10_to_f10f11f11(void *dest, const void *data, uint32_t width, uint32_t height) {
    const std::span texels(static_cast<const uint32_t *>(data), width * height);
    std::ranges::transform(texels, static_cast<uint32_t *>(dest), [](uint32_t texel) {
        return (texel >> 21) | (((texel >> 10) & 0x7FF) << 11) | ((texel & 0x3FF) << 22);
    });
}

void convert_u10u10u10u2_to_u2u10u10u10(void *dest, const void *data, uint32_t width, uint32_t height) {
    const std::span texels(static_cast<const uint32_t *>(data), width * height);
    std::ranges::transform(texels, static_cast<uint32_t *>(dest), [](uint32_t texel) { return std::rotr(texel, 2); });
}

void convert_f32m_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height) {
    auto dst = static_cast<uint32_t *>(dest);
    auto src = static_cast<const uint32_t *>(data);

    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t col = 0; col < width; ++col) {
            const uint32_t src_value = src[row * width + col];
            dst[row * width + col] = src_value & 0x7FFFFFFF;
        }
    }
}

static uint16_t f10_to_f16(const uint16_t f10) {
    // f16 has a 10 bit mantissa and a 5 bit exponent
    // f10 has a 5 bit mantissa and a 5 bit exponent
    // so we just need to put the exponent in the right location, add zeros to the mantissa
    // and it should work
    // Note: I don't think this works for subnormal numbers
    const uint16_t exponent = (f10 >> 5) & 0b11111;
    const uint16_t mantissa = f10 & 0b11111;
    const uint16_t f16 = (exponent << 10) | (mantissa << 5);
    return f16;
}

void convert_u2f10f10f10_to_f16f16f16f16(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format) {
    auto dst = static_cast<std::array<uint16_t, 4> *>(dest);
    auto src = static_cast<const uint32_t *>(data);

    // are the 2 alpha bits in the upper or lower bits of the pixel ?
    const bool is_alpha_upper = !has_low_alpha(format);

    // f16 values for u2 channel
    constexpr uint16_t u2_to_f16[4] = { 0, 0x3555, 0x3955, 0x3c00 }; /*{0,1/3,2/3,1}*/

    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t col = 0; col < width; ++col) {
            uint32_t src_value = src[row * width + col];
            int dst_idx;
            // first get the 2 alpha bits
            if (is_alpha_upper) {
                dst[row * width + col][3] = u2_to_f16[(src_value >> 30)];
                dst_idx = 0;
            } else {
                dst[row * width + col][0] = u2_to_f16[(src_value & 0b11)];
                dst_idx = 1;
                src_value >>= 2;
            }

            // decode the 3 rgb components
            for (int i = 0; i < 3; i++) {
                const uint16_t comp = src_value & ((1 << 10) - 1);
                src_value >>= 10;
                dst[row * width + col][dst_idx++] = f10_to_f16(comp);
            }
        }
    }
}

uint32_t get_compressed_size(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height) {
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return ((width + 3) / 4) * ((height + 3) / 4) * 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC7:
        return ((width + 3) / 4) * ((height + 3) / 4) * 16;

        // each ASTC block is always 128 bits (16 bytes)
#define ASTC_FMT(b_x, b_y)                              \
    case SCE_GXM_TEXTURE_BASE_FORMAT_ASTC##b_x##x##b_y: \
        return ((width + b_x - 1) / b_x) * ((height + b_y - 1) / b_y) * 16;

#include "astc_formats.inc"
#undef ASTC_FMT

    default:
        LOG_ERROR("Invalid block compressed texture format: {}", fmt::underlying(base_format));
        return 0;
    }
}

} // namespace renderer::texture

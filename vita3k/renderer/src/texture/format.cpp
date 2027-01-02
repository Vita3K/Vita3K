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
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/functions.h>
#include <util/float_to_half.h>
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
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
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

static SceGxmTextureFormat make_format(SceGxmTextureBaseFormat base_format, uint32_t swizzle) {
    return static_cast<SceGxmTextureFormat>(base_format | swizzle);
}

SceGxmTextureFormat get_upload_format(const SceGxmTexture &texture) {
    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const uint32_t swizzle = format & SCE_GXM_TEXTURE_SWIZZLE_MASK;
    const uint32_t high_alpha = with_high_alpha(static_cast<SceGxmTextureSwizzle4Mode>(swizzle));
    const bool has_gamma = texture.gamma_mode != 0;
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
        // a U8U8U8U8 texel whose alpha is 1 has the same order of fields
        return make_format(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, swizzle == SCE_GXM_TEXTURE_SWIZZLE3_RGB ? SCE_GXM_TEXTURE_SWIZZLE4_1RGB : SCE_GXM_TEXTURE_SWIZZLE4_1BGR);
    case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
        return make_format(SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16, SCE_GXM_TEXTURE_SWIZZLE4_1BGR);
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
        return make_format(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, high_alpha);
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
        return has_gamma ? make_format(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, high_alpha) : format;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return has_gamma ? make_format(SCE_GXM_TEXTURE_BASE_FORMAT_F16, swizzle) : format;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return has_gamma ? make_format(SCE_GXM_TEXTURE_BASE_FORMAT_F16F16, swizzle) : format;
    default:
        return format;
    }
}

// How a Vita widens a field to 8 bits: its high bits are repeated in the low bits
static uint32_t expand_to_u8(uint32_t value, uint32_t bits) {
    uint32_t result = value << (8 - bits);
    for (uint32_t filled = bits; filled < 8; filled += bits)
        result |= result >> filled;
    return result & 0xFF;
}

static void widen_fields(uint32_t *dst, const uint16_t *src, const uint32_t count, const SceGxmTextureFormat format) {
    // the width of each field, from the least significant one, the order of the bytes of the result
    std::array<uint32_t, 4> widths = { 4, 4, 4, 4 };
    if (gxm::get_base_format(format) == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5)
        widths = { 5, 6, 5, 0 };
    else if (gxm::get_base_format(format) == SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5)
        widths = { 5, 5, 5, 1 };
    const bool low_alpha = has_low_alpha(format);

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t texel = low_alpha ? std::rotr(src[i], widths[3]) : src[i];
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

// The half floats that the values of 8 bits stand for
static std::array<uint16_t, 256> make_numbers(bool has_gamma) {
    std::array<uint16_t, 256> numbers;
    for (int i = 0; i < 256; i++) {
        float number = i / 255.0f;
        if (has_gamma)
            number = number <= 0.04045f ? number / 12.92f : std::pow((number + 0.055f) / 1.055f, 2.4f);
        numbers[i] = util::encode_flt16(number);
    }
    return numbers;
}

// The gamma mode has a bit for red and one for green
static void decode_gamma(uint16_t *dst, const uint8_t *src, const uint32_t count, const uint32_t components, const uint32_t gamma_mode) {
    static const std::array numbers = { make_numbers(false), make_numbers(true) };
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t component = 0; component < components; component++)
            *dst++ = numbers[gamma_mode >> component & 1][*src++];
    }
}

static uint16_t get_unsigned_half(uint32_t bits) {
    return util::encode_flt16(static_cast<uint8_t>(bits) / 255.0f);
}
static uint16_t get_signed_half(uint32_t bits) {
    return util::encode_flt16(std::max(static_cast<int8_t>(bits) / 127.0f, -1.0f));
}

// Red and green of S5S5U6 have a sign. Their fields are widened with the bits after it.
static void convert_s5s5u6(std::array<uint16_t, 4> *dst, const uint16_t *src, const uint32_t count, const bool has_low_blue) {
    const auto [red, green, blue] = has_low_blue ? std::array{ 11, 6, 0 } : std::array{ 0, 5, 10 };
    const auto widen_signed = [](uint32_t field) { return (field & 0x1F) << 3 | (field >> 1 & 7); };
    for (uint32_t i = 0; i < count; i++)
        dst[i] = { get_signed_half(widen_signed(src[i] >> red)), get_signed_half(widen_signed(src[i] >> green)), get_unsigned_half(expand_to_u8(src[i] >> blue & 0x3F, 6)), 0 };
}

// Green and blue of X8S8S8U8 have a sign
static void convert_x8s8s8u8(std::array<uint16_t, 4> *dst, const uint32_t *src, const uint32_t count, const bool has_low_blue) {
    const auto [red, blue] = has_low_blue ? std::array{ 16, 0 } : std::array{ 0, 16 };
    for (uint32_t i = 0; i < count; i++)
        dst[i] = { get_unsigned_half(src[i] >> red), get_signed_half(src[i] >> 8), get_signed_half(src[i] >> blue), 0 };
}

void convert_to_upload_format(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTexture &texture) {
    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const uint32_t count = width * height;
    const uint32_t components = gxm::get_num_components(base_format);
    const bool has_low_blue = (format & SCE_GXM_TEXTURE_SWIZZLE_MASK) == SCE_GXM_TEXTURE_SWIZZLE3_RGB;
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
        std::ranges::transform(std::span(static_cast<const uint32_t *>(data), count), static_cast<uint32_t *>(dest),
            [bits = has_low_alpha(format) ? 8 : 0](uint32_t texel) { return std::rotr(texel, bits); });
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
        decode_gamma(static_cast<uint16_t *>(dest), static_cast<const uint8_t *>(data), count, components, texture.gamma_mode);
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5: {
        // The bytes fit in the second half of the result, and each one is read before it is overwritten
        uint8_t *const bytes = static_cast<uint8_t *>(dest) + count * components;
        decompress_compressed_texture(base_format, bytes, data, width, height);
        decode_gamma(static_cast<uint16_t *>(dest), bytes, count, components, texture.gamma_mode);
        break;
    }
    case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6:
        convert_s5s5u6(static_cast<std::array<uint16_t, 4> *>(dest), static_cast<const uint16_t *>(data), count, has_low_blue);
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
        convert_x8s8s8u8(static_cast<std::array<uint16_t, 4> *>(dest), static_cast<const uint32_t *>(data), count, has_low_blue);
        break;
    default:
        widen_fields(static_cast<uint32_t *>(dest), static_cast<const uint16_t *>(data), count, format);
        break;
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

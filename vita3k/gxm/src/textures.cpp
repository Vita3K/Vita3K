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

#include <gxm/functions.h>
#include <gxm/types.h>
#include <mem/functions.h>

#include <cassert>
#include <utility>

namespace gxm {
bool copy_guest_texture(MemState &mem, uint32_t textures, uint32_t index, uint32_t source) {
    if (!textures || !source || index >= SCE_GXM_MAX_TEXTURE_UNITS)
        return false;
    SceGxmTexture texture{};
    const uint64_t address = uint64_t(textures) + uint64_t(index) * sizeof(texture);
    return address + sizeof(texture) <= (uint64_t{ 1 } << 32)
        && read_guest_memory(mem, source, &texture, sizeof(texture))
        && write_guest_memory(mem, static_cast<Address>(address), &texture, sizeof(texture));
}

uint32_t get_width(const SceGxmTexture &texture) {
    if (texture.texture_type() != SCE_GXM_TEXTURE_SWIZZLED && texture.texture_type() != SCE_GXM_TEXTURE_CUBE) {
        return texture.width + 1;
    }
    return 1u << texture.width_base2;
}

uint32_t get_height(const SceGxmTexture &texture) {
    if (texture.texture_type() != SCE_GXM_TEXTURE_SWIZZLED && texture.texture_type() != SCE_GXM_TEXTURE_CUBE) {
        return texture.height + 1;
    }
    return 1u << texture.height_base2;
}

SceGxmTextureFormat get_format(const SceGxmTexture &texture) {
    return static_cast<SceGxmTextureFormat>(
        texture.base_format << 24 | texture.format0 << 31 | texture.swizzle_format << 12);
}

SceGxmTextureBaseFormat get_base_format(SceGxmTextureFormat src) {
    return static_cast<SceGxmTextureBaseFormat>(src & SCE_GXM_TEXTURE_BASE_FORMAT_MASK);
}

uint32_t get_num_components(SceGxmTextureBaseFormat fmt) {
    switch (fmt) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
        return 1;

    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return 2;

    // 3 components
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return 3;

    // 4 components
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
        return 4;

    default:
        return 0;
    }
}

uint32_t get_stride_in_bytes(const SceGxmTexture &texture) {
    assert(texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED);
    return ((texture.mip_filter | (texture.min_filter << 1) | (texture.mip_count << 3) | (texture.lod_bias << 7) | (texture.stride_hi << 13)) + 1) * 4;
}

bool is_bcn_format(SceGxmTextureBaseFormat base_format) {
    return base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC4
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC4
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC5
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC5
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC7;
}

bool is_pvrt_format(SceGxmTextureBaseFormat base_format) {
    return base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP;
}

bool is_etc_format(SceGxmTextureBaseFormat base_format) {
    return base_format == SCE_GXM_TEXTURE_BASE_FORMAT_ETC1;
}

bool is_block_compressed_format(SceGxmTextureBaseFormat base_format) {
    return is_bcn_format(base_format) || is_pvrt_format(base_format) || is_etc_format(base_format);
}

uint32_t bits_per_pixel(SceGxmTextureBaseFormat base_format) {
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
        return 16;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
        return 32;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
        return 64;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        return 2;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC7:
        return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
        return 12;
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
        return 16;
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
        return 24;
    default:
        // we can't use an integer for astc textures
        return 1;
    }
}

std::pair<uint32_t, uint32_t> get_block_size(SceGxmTextureBaseFormat base_format) {
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC7:
        return { 4, 4 };

    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        return { 8, 4 };

    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return { 4, 4 };

    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        return { 4, 4 };

    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
        return { 2, 1 };

    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
        return { 2, 2 };
#define ASTC_FMT(b_x, b_y)                              \
    case SCE_GXM_TEXTURE_BASE_FORMAT_ASTC##b_x##x##b_y: \
        return { b_x, b_y };

        // Note: not the cleanest thing to do, but anyway
#include "../../renderer/src/texture/astc_formats.inc"
#undef ASTC_FMT

    default:
        return { 1, 1 };
    }
}

bool is_paletted_format(SceGxmTextureBaseFormat base_format) {
    return base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P8 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4;
}

bool is_yuv_format(SceGxmTextureBaseFormat base_format) {
    return ((base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2)
        || (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3)
        || (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV422));
}

// The color and the texture format of the same pixels
static constexpr std::pair<SceGxmColorBaseFormat, SceGxmTextureBaseFormat> COLOR_AND_TEXTURE_FORMATS[] = {
    { SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8, SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 },
    { SCE_GXM_COLOR_BASE_FORMAT_U8U8U8, SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8 },
    { SCE_GXM_COLOR_BASE_FORMAT_U5U6U5, SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5 },
    { SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5, SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5 },
    { SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4, SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4 },
    { SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2, SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2 },
    { SCE_GXM_COLOR_BASE_FORMAT_F16, SCE_GXM_TEXTURE_BASE_FORMAT_F16 },
    { SCE_GXM_COLOR_BASE_FORMAT_F16F16, SCE_GXM_TEXTURE_BASE_FORMAT_F16F16 },
    { SCE_GXM_COLOR_BASE_FORMAT_F32, SCE_GXM_TEXTURE_BASE_FORMAT_F32 },
    { SCE_GXM_COLOR_BASE_FORMAT_S16, SCE_GXM_TEXTURE_BASE_FORMAT_S16 },
    { SCE_GXM_COLOR_BASE_FORMAT_S16S16, SCE_GXM_TEXTURE_BASE_FORMAT_S16S16 },
    { SCE_GXM_COLOR_BASE_FORMAT_U16, SCE_GXM_TEXTURE_BASE_FORMAT_U16 },
    { SCE_GXM_COLOR_BASE_FORMAT_U16U16, SCE_GXM_TEXTURE_BASE_FORMAT_U16U16 },
    { SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10, SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10 },
    { SCE_GXM_COLOR_BASE_FORMAT_U8, SCE_GXM_TEXTURE_BASE_FORMAT_U8 },
    { SCE_GXM_COLOR_BASE_FORMAT_S8, SCE_GXM_TEXTURE_BASE_FORMAT_S8 },
    { SCE_GXM_COLOR_BASE_FORMAT_S5S5U6, SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6 },
    { SCE_GXM_COLOR_BASE_FORMAT_U8U8, SCE_GXM_TEXTURE_BASE_FORMAT_U8U8 },
    { SCE_GXM_COLOR_BASE_FORMAT_S8S8, SCE_GXM_TEXTURE_BASE_FORMAT_S8S8 },
    { SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8, SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8 },
    { SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16, SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16 },
    { SCE_GXM_COLOR_BASE_FORMAT_F32F32, SCE_GXM_TEXTURE_BASE_FORMAT_F32F32 },
    { SCE_GXM_COLOR_BASE_FORMAT_F11F11F10, SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10 },
    { SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9, SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9 },
    { SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10, SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10 },
};

SceGxmTextureFormat get_texture_format(SceGxmColorFormat format) {
    // By the number of components and their order
    static constexpr uint32_t SWIZZLES[4][4] = {
        { SCE_GXM_TEXTURE_SWIZZLE1_000R, SCE_GXM_TEXTURE_SWIZZLE1_RRRR },
        { SCE_GXM_TEXTURE_SWIZZLE2_00GR, SCE_GXM_TEXTURE_SWIZZLE2_00RG, SCE_GXM_TEXTURE_SWIZZLE2_RGGG, SCE_GXM_TEXTURE_SWIZZLE2_GRGR },
        { SCE_GXM_TEXTURE_SWIZZLE3_BGR, SCE_GXM_TEXTURE_SWIZZLE3_RGB },
        { SCE_GXM_TEXTURE_SWIZZLE4_ABGR, SCE_GXM_TEXTURE_SWIZZLE4_ARGB, SCE_GXM_TEXTURE_SWIZZLE4_RGBA, SCE_GXM_TEXTURE_SWIZZLE4_BGRA },
    };

    // Only old apps have the one color format that is not in the table
    SceGxmTextureBaseFormat texture_format = SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8;
    for (const auto &[color, texture] : COLOR_AND_TEXTURE_FORMATS) {
        if (color == get_base_format(format))
            texture_format = texture;
    }
    const uint32_t order = (format & SCE_GXM_COLOR_SWIZZLE_MASK) >> 20;
    return static_cast<SceGxmTextureFormat>(texture_format | SWIZZLES[get_num_components(texture_format) - 1][order]);
}

std::optional<SceGxmColorBaseFormat> get_color_format(SceGxmTextureBaseFormat format) {
    if (format == SCE_GXM_TEXTURE_BASE_FORMAT_U32U32)
        return SCE_GXM_COLOR_BASE_FORMAT_F32F32;
    for (const auto &[color, texture] : COLOR_AND_TEXTURE_FORMATS) {
        if (texture == format)
            return color;
    }
    return std::nullopt;
}

bool convert_color_format_to_texture_format(SceGxmColorFormat format, SceGxmTextureFormat &dest_format) {
    const SceGxmTextureFormat texture_format = get_texture_format(format);
    const auto color_format = get_color_format(get_base_format(texture_format));
    if (!color_format || *color_format != get_base_format(format))
        return false;
    dest_format = texture_format;
    return true;
}
} // namespace gxm

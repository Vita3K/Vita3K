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
#include <renderer/functions.h>
#include <renderer/pvrt-dec.h>
#include <renderer/surface_layout.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

// Decoders for textures made of blocks, which have to be in rows. UBC and SBC give exactly the texels of the GPU.
namespace renderer::texture {

// Red, green, blue and alpha
using Color = std::array<int, 4>;

static uint32_t pack(const Color &color) {
    return color[0] | color[1] << 8 | color[2] << 16 | static_cast<uint32_t>(color[3]) << 24;
}

// UBC1: two colors of 5, 6 and 5 bits, and 2 bits for each texel. There are two more colors between them if the first
// one is larger, else one more and transparent black.
static void decode_color_block(const uint8_t *block, uint32_t *texels) {
    const uint32_t first = block[0] | block[1] << 8;
    const uint32_t second = block[2] | block[3] << 8;
    const auto widen = [](uint32_t color) -> Color {
        const int red = color >> 11, green = (color >> 5) & 0x3F, blue = color & 0x1F;
        return { red << 3 | red >> 2, green << 2 | green >> 4, blue << 3 | blue >> 2, 255 };
    };
    std::array<Color, 4> colors = { widen(first), widen(second) };
    for (uint32_t i = 0; i < 4; i++) {
        const int a = colors[0][i], b = colors[1][i];
        colors[2][i] = first > second ? (2 * a + b + 1) / 3 : (a + b + 1) / 2;
        colors[3][i] = first > second ? (a + 2 * b + 1) / 3 : 0;
    }
    for (uint32_t i = 0; i < 16; i++)
        texels[i] = pack(colors[block[4 + i / 4] >> (i % 4 * 2) & 3]);
}

// UBC4 and SBC4: two values of 8 bits, and 3 bits for each texel. There are six more values between them if the first
// one is larger, else four more, the lowest and the highest one. The texels are step bytes apart.
template <typename Value>
static void decode_value_block(const uint8_t *block, uint8_t *texels, uint32_t step) {
    // The lowest value of SBC4 is -127, -128 means the same
    const int first = std::max<int>(static_cast<Value>(block[0]), -127), second = std::max<int>(static_cast<Value>(block[1]), -127);
    const int count = first > second ? 7 : 5;
    std::array<int, 8> values = { first, second };
    for (int i = 1; i < count; i++) {
        const int sum = (count - i) * first + i * second;
        values[i + 1] = (sum + (sum < 0 ? -count : count) / 2) / count;
    }
    if (count == 5) {
        values[6] = std::numeric_limits<Value>::min();
        values[7] = std::numeric_limits<Value>::max();
    }
    uint64_t bits = 0;
    std::memcpy(&bits, block + 2, 6);
    for (uint32_t i = 0; i < 16; i++, bits >>= 3)
        texels[i * step] = static_cast<uint8_t>(values[bits & 7]);
}

// UBC2 and UBC3 have alpha, then a block like UBC1. The order of its colors counts too, unlike in BC2 and BC3.
static void decode_ubc2_block(const uint8_t *block, uint32_t *texels) {
    decode_color_block(block + 8, texels);
    for (uint32_t i = 0; i < 16; i++)
        texels[i] = (texels[i] & 0xFFFFFF) | (block[i / 2] >> (i % 2 * 4) & 0xFu) * 0x11 << 24;
}

static void decode_ubc3_block(const uint8_t *block, uint32_t *texels) {
    decode_color_block(block + 8, texels);
    decode_value_block<uint8_t>(block, reinterpret_cast<uint8_t *>(texels) + 3, 4);
}

template <typename Value>
static void decode_bc4_block(const uint8_t *block, uint8_t *texels) {
    decode_value_block<Value>(block, texels, 1);
}

template <typename Value>
static void decode_bc5_block(const uint8_t *block, uint16_t *texels) {
    decode_value_block<Value>(block, reinterpret_cast<uint8_t *>(texels), 2);
    decode_value_block<Value>(block + 8, reinterpret_cast<uint8_t *>(texels) + 1, 2);
}

// ETC1: a color for each half of the block, and 2 bits for each texel that say how much brighter or darker it is
static void decode_etc1_block(const uint8_t *block, uint32_t *texels) {
    static constexpr int DISTANCES[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
    const bool has_difference = block[3] & 2, is_split_in_rows = block[3] & 1;
    std::array<Color, 2> colors;
    for (uint32_t i = 0; i < 3; i++) {
        if (has_difference) {
            // 5 bits, and a signed number of 3 bits from there to the second color
            const int first = block[i] >> 3, second = (first + ((block[i] & 7) ^ 4) - 4) & 0x1F;
            colors[0][i] = first << 3 | first >> 2;
            colors[1][i] = second << 3 | second >> 2;
        } else {
            colors[0][i] = (block[i] >> 4) * 0x11;
            colors[1][i] = (block[i] & 0xF) * 0x11;
        }
    }
    std::array<std::array<uint32_t, 4>, 2> palettes;
    for (uint32_t half = 0; half < 2; half++) {
        const auto &distances = DISTANCES[block[3] >> (half ? 2 : 5) & 7];
        for (uint32_t i = 0; i < 4; i++) {
            const int distance = i < 2 ? distances[i] : -distances[i - 2];
            const auto add = [&](int value) { return std::clamp(value + distance, 0, 255); };
            palettes[half][i] = pack({ add(colors[half][0]), add(colors[half][1]), add(colors[half][2]), 255 });
        }
    }
    const uint32_t bits = block[4] << 24 | block[5] << 16 | block[6] << 8 | block[7];
    for (uint32_t i = 0; i < 16; i++) {
        const uint32_t x = i % 4, y = i / 4, bit = x * 4 + y;
        texels[i] = palettes[(is_split_in_rows ? y : x) / 2][(bits >> bit & 1) | (bits >> (bit + 15) & 2)];
    }
}

// Decodes blocks of 4x4 texels with function
template <typename Texel>
static void decode_blocks(void *dest, const void *data, uint32_t width, uint32_t height, uint32_t block_size, void (*function)(const uint8_t *, Texel *)) {
    auto *texels = static_cast<Texel *>(dest);
    auto *block = static_cast<const uint8_t *>(data);
    for (uint32_t y = 0; y < height; y += 4) {
        for (uint32_t x = 0; x < width; x += 4, block += block_size) {
            std::array<Texel, 16> decoded;
            function(block, decoded.data());
            for (uint32_t row = 0; row < 4; row++)
                std::ranges::copy_n(&decoded[row * 4], 4, texels + (y + row) * width + x);
        }
    }
}

void resolve_z_order_compressed_texture(SceGxmTextureBaseFormat format, void *dest, const void *data, uint32_t width, uint32_t height) {
    const auto [block_width, block_height] = gxm::get_block_size(format);
    const uint32_t columns = width / block_width, rows = height / block_height;
    const uint32_t block_size = block_width * block_height * gxm::bits_per_pixel(format) / 8;
    const layout::Image image{ layout::Type::Swizzled, columns, rows, columns, block_size };
    layout::to_linear(image, static_cast<const uint8_t *>(data), static_cast<uint8_t *>(dest), columns * block_size, { 0, 0, columns, rows });
}

void decompress_compressed_texture(SceGxmTextureBaseFormat format, void *dest, const void *data, uint32_t width, uint32_t height) {
    switch (format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
        return decode_blocks(dest, data, width, height, 8, decode_color_block);
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
        return decode_blocks(dest, data, width, height, 16, decode_ubc2_block);
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
        return decode_blocks(dest, data, width, height, 16, decode_ubc3_block);
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return decode_blocks(dest, data, width, height, 8, decode_bc4_block<uint8_t>);
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return decode_blocks(dest, data, width, height, 8, decode_bc4_block<int8_t>);
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return decode_blocks(dest, data, width, height, 16, decode_bc5_block<uint8_t>);
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return decode_blocks(dest, data, width, height, 16, decode_bc5_block<int8_t>);
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return decode_blocks(dest, data, width, height, 8, decode_etc1_block);
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
        // This one takes swizzled blocks
        pvr::PVRTDecompressPVRTC(data, gxm::get_block_size(format).first == 8, width, height, format >= SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP, static_cast<uint8_t *>(dest));
        return;
    default:
        LOG_ERROR("Trying to decompress unknown format {}", log_hex(format));
    }
}

} // namespace renderer::texture

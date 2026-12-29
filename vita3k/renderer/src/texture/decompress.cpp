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
#include <renderer/surface_layout.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

// Decoders for textures made of blocks, which have to be in rows. UBC, SBC and PVRT give exactly the texels of the GPU.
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

// PVRT: bits for the texels and two colors in the middle of the block, which change evenly to the ones of the next blocks
struct PVRTBlock {
    uint32_t texels;
    uint32_t colors;
};

// The blocks of a level. Their numbers are powers of two, and they start again after the last one.
struct PVRTBlocks {
    const PVRTBlock *blocks;
    uint32_t columns;
    uint32_t rows;

    const PVRTBlock &get(uint32_t column, uint32_t row) const {
        return blocks[(row & (rows - 1)) * columns + (column & (columns - 1))];
    }
};

// Red, green and blue with 5 bits and alpha with 4 bits of the first color of a block, then the same of the second one
using ColorPair = std::array<int16_t, 8>;

static ColorPair get_colors(uint32_t bits, bool is_pvrtii) {
    const auto get = [bits](uint32_t shift, uint32_t count) -> int16_t { return bits >> shift & ((1 << count) - 1); };
    const auto get_5_of_4 = [get](uint32_t shift) -> int16_t { return get(shift, 4) << 1 | get(shift + 3, 1); };
    ColorPair colors;
    if (bits & (is_pvrtii ? 0x80000000 : 0x8000)) {
        colors = { get(10, 5), get(5, 5), get_5_of_4(1), 15 };
    } else {
        const int16_t blue = get(1, 3) << 2 | get(2, 2);
        colors = { get_5_of_4(8), get_5_of_4(4), blue, static_cast<int16_t>(get(12, 3) * 2) };
    }
    const bool is_second_opaque = bits & 0x80000000;
    colors[4] = is_second_opaque ? get(26, 5) : get_5_of_4(24);
    colors[5] = is_second_opaque ? get(21, 5) : get_5_of_4(20);
    colors[6] = is_second_opaque ? get(16, 5) : get_5_of_4(16);
    colors[7] = is_second_opaque ? 15 : get(28, 3) * 2 + is_pvrtii;
    return colors;
}

// How much of the second color a texel has, in eighths
static constexpr std::array<int, 4> WEIGHTS = { 0, 3, 5, 8 };

// With 1 bit for each texel of 8x4 blocks. When bit 0 of the colors is set, only every other texel has bits, 2 each.
static int get_stored_weight(const PVRTBlock &block, uint32_t x, uint32_t y) {
    const uint32_t bit = y % 4 * 8 + x % 8;
    if (!(block.colors & 1))
        return block.texels >> bit & 1 ? 8 : 0;
    const uint32_t bits = block.texels >> (bit & ~1) & 3;
    // The low bits of these two say what the texels without bits are made of
    if (bit == 0 || (bit == 20 && block.texels & 1))
        return bits & 2 ? 8 : 0;
    return WEIGHTS[bits];
}

static int get_weight(const PVRTBlocks &blocks, const PVRTBlock &block, uint32_t x, uint32_t y) {
    if (!(block.colors & 1) || (x ^ y) % 2 == 0)
        return get_stored_weight(block, x, y);
    const auto get_next = [&](int column, int row) {
        return get_stored_weight(blocks.get((x + column) / 8, (y + row) / 4), x + column, y + row);
    };
    const bool has_one_direction = block.texels & 1, is_in_column = block.texels >> 20 & 1;
    const int in_row = has_one_direction && is_in_column ? 0 : get_next(-1, 0) + get_next(1, 0);
    const int in_column = has_one_direction && !is_in_column ? 0 : get_next(0, -1) + get_next(0, 1);
    return has_one_direction ? (in_row + in_column + 1) / 2 : (in_row + in_column + 2) / 4;
}

template <uint32_t block_width, bool is_pvrtii>
static void decode_pvrt(uint32_t *dest, const PVRTBlocks &blocks) {
    // Blocks of the second kind can give their texels a color of one of the four blocks around them. Values 0 and 1 are the
    // colors of the upper left block, or of the lower right one if the bit of the texel is set here. Values 2 and 3 are
    // those of the upper right block, or with the bit of the lower left one.
    static constexpr std::array<uint16_t, 4> PALETTE_BLOCKS = { 0xC880, 0xEC00, 0xF710, 0x7330 };
    const uint32_t width = blocks.columns * block_width, height = blocks.rows * 4;

    // Each step does the texels between the middles of four blocks
    for (uint32_t row = 0; row < blocks.rows; row++) {
        for (uint32_t column = 0; column < blocks.columns; column++) {
            std::array<PVRTBlock, 4> around;
            std::array<ColorPair, 4> colors;
            for (uint32_t i = 0; i < 4; i++) {
                around[i] = blocks.get(column + i % 2, row + i / 2);
                colors[i] = get_colors(around[i].colors, is_pvrtii);
            }
            // Each texel takes the colors of its own block then
            const bool is_hard = is_pvrtii && (around[0].colors & 0x8000);

            for (uint32_t v = 0; v < 4; v++) {
                const uint32_t y = (row * 4 + 2 + v) % height;
                ColorPair left, right;
                for (uint32_t i = 0; i < 8; i++) {
                    left[i] = is_hard ? colors[v / 2 * 2][i] * 4 : colors[0][i] * (4 - v) + colors[2][i] * v;
                    right[i] = is_hard ? colors[v / 2 * 2 + 1][i] * 4 : colors[1][i] * (4 - v) + colors[3][i] * v;
                }
                for (uint32_t u = 0; u < block_width; u++) {
                    const uint32_t x = (column * block_width + block_width / 2 + u) % width;
                    const bool is_right = u >= block_width / 2;
                    const PVRTBlock &block = around[v / 2 * 2 + is_right];
                    const int amount = is_hard ? is_right * 8 : u * (8 / block_width);
                    ColorPair mixed;
                    for (uint32_t i = 0; i < 8; i++) {
                        const int16_t sum = left[i] * (8 - amount) + right[i] * amount;
                        mixed[i] = i % 4 == 3 ? (sum >> 5) + (sum >> 1) : (sum >> 7) + (sum >> 2);
                    }

                    int weight;
                    if constexpr (block_width == 8) {
                        weight = get_weight(blocks, block, x, y);
                    } else {
                        const uint32_t bits = block.texels >> (y % 4 * 8 + x % 4 * 2) & 3;
                        weight = WEIGHTS[bits];
                        if (block.colors & 1 && is_hard && (u | v)) {
                            const uint32_t is_other = PALETTE_BLOCKS[bits] >> (v * 4 + u) & 1;
                            const ColorPair &pair = colors[bits < 2 ? is_other * 3 : 1 + is_other];
                            for (uint32_t i = 0; i < 4; i++) {
                                const int16_t value = pair[bits % 2 * 4 + i];
                                mixed[i] = mixed[i + 4] = i == 3 ? value * 0x11 : value << 3 | value >> 2;
                            }
                        } else if (block.colors & 1 && !is_hard && bits % 3 != 0) {
                            weight = 4;
                            if (bits == 2) {
                                // The alpha of these is 0, and the color too in the second kind
                                mixed[3] = mixed[7] = 0;
                                if (is_pvrtii)
                                    mixed = {};
                            }
                        }
                    }

                    Color result;
                    for (uint32_t i = 0; i < 4; i++)
                        result[i] = (mixed[i] * (8 - weight) + mixed[i + 4] * weight) >> 3;
                    dest[y * width + x] = pack(result);
                }
            }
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
    auto *texels = static_cast<uint32_t *>(dest);
    const auto [block_width, block_height] = gxm::get_block_size(format);
    const PVRTBlocks blocks{ static_cast<const PVRTBlock *>(data), width / block_width, height / block_height };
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
        return decode_pvrt<8, false>(texels, blocks);
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
        return decode_pvrt<4, false>(texels, blocks);
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        return decode_pvrt<8, true>(texels, blocks);
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
        return decode_pvrt<4, true>(texels, blocks);
    default:
        LOG_ERROR("Trying to decompress unknown format {}", log_hex(format));
    }
}

} // namespace renderer::texture

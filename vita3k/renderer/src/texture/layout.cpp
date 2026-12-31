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

#include <renderer/texture_layout.h>

#include <gxm/functions.h>
#include <util/align.h>

#include <algorithm>
#include <bit>

namespace renderer::texture {

uint32_t get_level_count(const SceGxmTexture &texture) {
    const uint32_t size = std::max(gxm::get_width(texture), gxm::get_height(texture));
    return std::min<uint32_t>(texture.true_mip_count(), std::bit_width(size));
}

TextureLayout get_texture_layout(const SceGxmTexture &texture) {
    const SceGxmTextureType type = texture.texture_type();
    const SceGxmTextureBaseFormat format = gxm::get_base_format(gxm::get_format(texture));
    const uint32_t bits_per_texel = gxm::bits_per_pixel(format);
    const uint32_t width = gxm::get_width(texture);
    const uint32_t height = gxm::get_height(texture);
    const bool is_cube = type == SCE_GXM_TEXTURE_CUBE || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    // With a mip count of 0 there is no space for more levels
    const bool has_space_for_levels = texture.mip_count != 0xF;

    TextureLayout result{
        .type = layout::Type::Swizzled,
        .face_count = is_cube ? 6u : 1u,
        .level_count = get_level_count(texture),
    };

    // Rows and columns come in groups of these. The blocks of P4 are only for the names of texture packs.
    auto [group_width, group_height] = format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 ? std::pair(1u, 1u) : gxm::get_block_size(format);
    if (type == SCE_GXM_TEXTURE_LINEAR || type == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        result.type = layout::Type::Linear;
        group_width = type == SCE_GXM_TEXTURE_LINEAR ? 8 : group_width;
    } else if (type == SCE_GXM_TEXTURE_TILED) {
        result.type = layout::Type::Tiled;
        group_width = 32;
        group_height = 32;
    }

    // The space of a level is the one of a texture whose sides are powers of two
    const bool is_packed = type == SCE_GXM_TEXTURE_LINEAR && !has_space_for_levels;
    const uint32_t space_width = is_packed ? width : next_power_of_two(width);
    const uint32_t space_height = is_packed ? height : next_power_of_two(height);
    // Each face of a cube has space for all levels
    const uint32_t space_count = is_cube && has_space_for_levels ? std::bit_width(std::max(space_width, space_height)) : result.level_count;
    for (uint32_t i = 0; i < space_count; i++) {
        TextureLevel &level = result.levels[i];
        level.offset = result.face_size;
        level.width = std::max(width >> i, 1u);
        level.height = std::max(height >> i, 1u);
        level.stride = level.width;
        level.rows = level.height;
        if (result.type == layout::Type::Swizzled) {
            level.stride = next_power_of_two(level.width);
            level.rows = next_power_of_two(level.height);
        } else if (type == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
            level.stride = gxm::get_stride_in_bytes(texture) * 8 / bits_per_texel;
        }
        level.stride = align(level.stride, group_width);
        level.rows = align(level.rows, group_height);
        level.space_width = std::max(space_width >> i, 1u);
        level.space_height = std::max(space_height >> i, 1u);
        result.face_size += (align(level.space_width, group_width) * align(level.space_height, group_height) * bits_per_texel + 7) / 8;
    }

    // Large faces start at a multiple of 2048 bytes
    const uint32_t large_size = bits_per_texel <= 8 ? 32 : (bits_per_texel <= 32 ? 16 : 8);
    const bool is_large = is_cube && has_space_for_levels && std::min(space_width, space_height) >= large_size;
    result.face_size = align(result.face_size, is_large ? 2048 : 4);
    return result;
}

uint32_t get_texture_size(const SceGxmTexture &texture) {
    const TextureLayout layout = get_texture_layout(texture);
    const TextureLevel &last = layout.levels[layout.level_count - 1];
    const SceGxmTextureBaseFormat format = gxm::get_base_format(gxm::get_format(texture));
    const uint32_t bits_per_texel = gxm::bits_per_pixel(format);
    const uint32_t texels = last.stride * last.rows;
    const uint32_t space = last.space_width * last.space_height;
    uint32_t size = (texels * bits_per_texel + 7) / 8;
    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        // The last row ends past the stride if the texture is wider than it
        const uint32_t stride = gxm::get_stride_in_bytes(texture);
        size = stride * (last.rows - 1) + std::max(stride, (last.width * bits_per_texel + 7) / 8);
    } else if (format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2) {
        // The planes of a YUV420 texture are as far apart as its space says
        size = std::max(texels, space + texels / 2);
    } else if (format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3) {
        size = std::max(texels, space + space / 4 + texels / 4);
    }
    return (layout.face_count - 1) * layout.face_size + last.offset + size;
}

} // namespace renderer::texture

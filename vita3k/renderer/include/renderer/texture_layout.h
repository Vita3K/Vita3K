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
#include <renderer/surface_layout.h>

#include <array>
#include <cstdint>

// Where the levels and faces of a texture are in guest memory
namespace renderer::texture {

// All sizes are in texels
struct TextureLevel {
    // From the start of its face, in bytes
    uint32_t offset;
    uint32_t width;
    uint32_t height;
    // The memory it uses, with whole blocks and tiles
    uint32_t stride;
    uint32_t rows;
    // The size that says where the next level is, and the next plane of a YUV texture
    uint32_t space_width;
    uint32_t space_height;
};

struct TextureLayout {
    layout::Type type;
    uint32_t face_count;
    // In bytes, with the space up to the next face
    uint32_t face_size;
    uint32_t level_count;
    // Enough for the largest size that the fields of a texture can hold
    std::array<TextureLevel, 16> levels;
};

// A chain of levels ends with the one that has a single texel, whatever the mip count of the texture is
uint32_t get_level_count(const SceGxmTexture &texture);
TextureLayout get_texture_layout(const SceGxmTexture &texture);

// The size of all levels and faces in memory, up to the end of the last one
uint32_t get_texture_size(const SceGxmTexture &texture);

} // namespace renderer::texture

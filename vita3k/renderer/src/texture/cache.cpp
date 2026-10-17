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

#include <renderer/functions.h>

#include <renderer/profile.h>
#include <renderer/surface_layout.h>
#include <renderer/surface_tracking.h>
#include <renderer/texture_cache.h>
#include <renderer/texture_layout.h>

#include <gxm/functions.h>
#include <mem/ptr.h>
#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <cstring>
#include <numeric>
#include <span>
#if defined(__x86_64__) && !defined(__APPLE__)
#include <xxh_x86dispatch.h>
#else
#define XXH_INLINE_ALL
#include <xxhash.h>
#endif

namespace renderer {
namespace texture {

static uint64_t hash_data(const void *data, size_t size) {
    return XXH3_64bits(data, size);
}

static uint64_t hash_palette_data(const SceGxmTexture &texture, size_t count, const MemState &mem) {
    const uint32_t *const palette_bytes = get_texture_palette(texture, mem);
    return hash_data(palette_bytes, count * sizeof(uint32_t));
}

// Hashes the memory up to watch_begin and from watch_end on, and the palette
static uint64_t hash_texture_data(const SceGxmTexture &texture, uint32_t texture_size, Address watch_begin, Address watch_end, const MemState &mem) {
    const Address data = texture.data_addr << 2;
    if (!data)
        return 0;

    uint64_t data_hash = hash_data(Ptr<const void>(data).get(mem), watch_begin - data);
    data_hash = XXH3_64bits_withSeed(Ptr<const void>(watch_end).get(mem), data + texture_size - watch_end, data_hash);

    switch (gxm::get_base_format(gxm::get_format(texture))) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        return data_hash ^ hash_palette_data(texture, 16, mem);
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        return data_hash ^ hash_palette_data(texture, 256, mem);
    default:
        return data_hash;
    }
}

static uint64_t hash_unprotected_texture_data(const SceGxmTexture &texture, uint32_t texture_size,
    Address protect_begin, Address protect_end, const MemState &mem) {
    const Address address = texture.data_addr << 2;
    if (!address)
        return 0;

    return hash_texture_data(texture, texture_size, protect_begin, protect_end, mem);
}

// Function to hash an arbitrary swizzled texture in the most optimized way possible
// this is a recursive function which calls itself on the 4 higher block making the sizzle
// once a block entirely in the swizzle is found, it stops and hash it
// the pixels should be hash in the exact order they appear in the memory
static void hash_arbitrary_swizzled(const uint8_t *data, uint32_t width, uint32_t height, uint32_t texture_width, uint32_t texture_height, uint32_t texture_size, XXH3_state_t *hash_state) {
    if (width >= texture_width && height >= texture_height) {
        // whole block is included, hash it
        XXH3_64bits_update(hash_state, data, texture_size);
        return;
    }

    // divide the current block in 4 subblocks
    const uint32_t block_width = texture_width / 2;
    const uint32_t block_height = texture_height / 2;
    const uint32_t block_size = texture_size / 4;

    // we always hash the first subblock (it always contains something)
    hash_arbitrary_swizzled(data, width, height, block_width, block_height, block_size, hash_state);

    if (height > block_height) {
        hash_arbitrary_swizzled(data + block_size, width, height - block_height, block_width, block_height, block_size, hash_state);
    }

    if (width > block_width) {
        hash_arbitrary_swizzled(data + 2 * block_size, width - block_width, height, block_width, block_height, block_size, hash_state);
    }

    if (height > block_height && width > block_width) {
        hash_arbitrary_swizzled(data + 3 * block_size, width - block_width, height - block_height, block_width, block_height, block_size, hash_state);
    }
}

// hash only the visible pixels of a tiled texture
static void hash_unaligned_tiled(const uint8_t *data, uint32_t width, uint32_t height, uint32_t block_width, uint32_t block_height, uint32_t bpp, XXH3_state_t *hash_state) {
    // a tile is 32x32
    constexpr uint32_t tile_mask = 0x1F;

    const uint32_t width_down_aligned = align_down(width, 32);
    const uint32_t height_down_aligned = align_down(height, 32);

    // we need to take blocks into account, so consider a block line as
    // a 32xblock_height rectangle of pixels
    const uint32_t tile_block_lines = 32 / block_height;
    const uint32_t total_line_size = (32 * block_height * bpp) / 8;

    if (width == width_down_aligned) {
        // just hash everything (except the bottom) in one go
        const uint32_t hash_size = (width * height_down_aligned * bpp) / 8;
        XXH3_64bits_update(hash_state, data, hash_size);
        data += hash_size;
    } else {
        // need to hash block lines one by one
        const uint32_t block_lines = height_down_aligned / 32;
        const uint32_t filled_line_size = (width_down_aligned * 32 * bpp) / 8;
        const uint32_t end_line_used = ((width & tile_mask) * block_height * bpp) / 8;

        // we are only using the left of the tiles
        for (uint32_t block_line = 0; block_line < block_lines; block_line++) {
            XXH3_64bits_update(hash_state, data, filled_line_size);
            data += filled_line_size;

            for (uint32_t tile_block_line = 0; tile_block_line < tile_block_lines; tile_block_line++) {
                XXH3_64bits_update(hash_state, data, end_line_used);
                data += total_line_size;
            }
        }
    }

    if (height == height_down_aligned)
        // we are done
        return;

    // we are only using the top of the tiles
    const uint32_t tile_size = (32 * 32 * bpp) / 8;
    const uint32_t used_tile_size = (32 * (height & tile_mask) * bpp) / 8;
    const uint32_t nb_tiles_x = width_down_aligned / 32;
    for (uint32_t tile_x = 0; tile_x < nb_tiles_x; tile_x++) {
        XXH3_64bits_update(hash_state, data, used_tile_size);
        data += tile_size;
    }

    if (width == width_down_aligned)
        // we are done
        return;

    // We are only using the top left part of the bottom right tile
    const uint32_t end_line_used = ((width & tile_mask) * block_height * bpp) / 8;
    const uint32_t nb_lines_used = (height & tile_mask) / block_height;
    for (uint32_t line = 0; line < nb_lines_used; line++) {
        XXH3_64bits_update(hash_state, data, end_line_used);
        data += total_line_size;
    }
}

uint64_t hash_texture_nostride(const SceGxmTexture &texture, const MemState &mem) {
    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const Ptr<const uint8_t> data(texture.data_addr << 2);

    if (!data)
        return 0;

    uint32_t width = gxm::get_width(texture);
    uint32_t height = gxm::get_height(texture);
    auto [block_width, block_height] = gxm::get_block_size(base_format);
    width = align(width, block_width);
    height = align(height, block_height);

    // put the width and height of the texture in the hash
    // also put the gamma mode in case the same texture is used with and without srgb
    // and put the swizzle, although it's only used for textures with 3 or more components
    uint64_t hash = width << 16
        | height
        | static_cast<uint64_t>(texture.gamma_mode != 0) << 32
        | static_cast<uint64_t>(texture.swizzle_format) << 33;

    // handle paletted texture (create one hash for each variant)
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        hash ^= hash_palette_data(texture, 16, mem);
        // update the block dimensions in this case (needed for hashing latter)
        block_width = 2;
        block_height = 1;
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        hash ^= hash_palette_data(texture, 256, mem);
        break;
    default:
        break;
    }

    const uint32_t bpp = gxm::bits_per_pixel(base_format);

    // YUV textures are hashed with their whole first level, for YUV420 this includes the space between the planes
    if (gxm::is_yuv_format(base_format)) {
        const TextureLevel level = get_texture_layout(texture).levels[0];
        const uint32_t texels = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV422
            ? level.stride * (level.rows - 1) + std::max(level.stride, level.width)
            : align(level.space_width, 8) * level.space_height;
        hash ^= hash_data(data.get(mem), texels * bpp / 8);
        return hash;
    }

    // if there is no pixel in the stride, we can just hash the whole texture
    bool has_no_stride = true;
    uint32_t stride_in_pixels = width;
    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        stride_in_pixels = (gxm::get_stride_in_bytes(texture) * 8) / bpp;
        has_no_stride = stride_in_pixels == width;
        break;
    case SCE_GXM_TEXTURE_LINEAR:
        stride_in_pixels = align(width, 8);
        has_no_stride = stride_in_pixels == width;
        break;
    case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
    case SCE_GXM_TEXTURE_CUBE_ARBITRARY:
        // it has no stride if both width and height are powers of 2
        has_no_stride = (width & (width - 1)) == 0 && (height & (height - 1)) == 0;
        break;
    case SCE_GXM_TEXTURE_TILED:
        // it has no stride if both the width and height are multiple of the tile size (32)
        stride_in_pixels = align(width, 32);
        has_no_stride = (width & 0x1F) == 0 && (height & 0x1F) == 0;
        break;
    default:
        break;
    }

    if (has_no_stride) {
        // just hash the whole first mips and we are done
        // perform the computation with 64-bit integers for safety
        // I checked, width * height * bpp will always fit in a 32-bit unsigned integer
        uint32_t texture_size = (width * height * bpp) / 8;
        hash ^= hash_data(data.get(mem), texture_size);
        return hash;
    }

    // all the pixels are not in a contiguous memory range
    static XXH3_state_t *hash_state = XXH3_createState();
    XXH3_64bits_reset(hash_state);

    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR || texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        // hash line by line
        // need to take block compressed textures into account
        uint32_t block_stride_in_bytes = (stride_in_pixels * block_height * bpp) / 8;
        uint32_t block_width_in_bytes = (width * block_height * bpp) / 8;
        uint32_t nb_blocks_y = height / block_height;
        const uint8_t *data_loc = data.get(mem);
        for (uint32_t block_y = 0; block_y < nb_blocks_y; block_y++) {
            XXH3_64bits_update(hash_state, data_loc, block_width_in_bytes);
            data_loc += block_stride_in_bytes;
        }

        hash ^= XXH3_64bits_digest(hash_state);
        return hash;
    }

    if (texture.texture_type() == SCE_GXM_TEXTURE_TILED) {
        // some side tiles have non-used pixels
        hash_unaligned_tiled(data.get(mem), width, height, block_width, block_height, bpp, hash_state);

        hash ^= XXH3_64bits_digest(hash_state);
        return hash;
    }

    // texture is arbitrarily swizzled
    // hash completely used block by completely used block
    const uint32_t texture_width = next_power_of_two(width);
    const uint32_t texture_height = next_power_of_two(height);
    const uint32_t texture_size = (texture_width * texture_height * bpp) / 8;
    hash_arbitrary_swizzled(data.get(mem), width, height, texture_width, texture_height, texture_size, hash_state);
    hash ^= XXH3_64bits_digest(hash_state);
    return hash;
}

void finish_writes_to_texture(State &state, MemState &mem, const SceGxmTexture &texture) {
    const Address data = texture.data_addr << 2;
    finish_writes_to(state, mem, data, data + get_texture_size(texture));
    const SceGxmTextureBaseFormat format = gxm::get_base_format(gxm::get_format(texture));
    if (gxm::is_paletted_format(format)) {
        const Address palette = texture.palette_addr << 6;
        finish_writes_to(state, mem, palette, palette + (format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 ? 16 : 256) * sizeof(uint32_t));
    }
}
} // namespace texture

using namespace texture;

bool TextureCache::init(const bool hashless_texture_cache, const fs::path &texture_folder, std::string_view game_id, const size_t sampler_cache_size) {
    use_protect = hashless_texture_cache;

    // initialize the texture queue
    texture_queue.init(TextureCacheSize);
    // set the proper index of each entry
    for (size_t i = 0; i < TextureCacheSize; i++)
        texture_queue.items[i].content.index = static_cast<int>(i);

    // prevent stutter caused by the hashmap resizing
    texture_lookup.reserve(TextureCacheSize);

    use_sampler_cache = sampler_cache_size > 0;
    if (use_sampler_cache) {
        sampler_queue.init(sampler_cache_size);

        for (size_t i = 0; i < sampler_cache_size; i++)
            sampler_queue.items[i].content.index = static_cast<int>(i);

        sampler_lookup.reserve(sampler_cache_size);
    }

    const fs::path app_stem = fs::path(std::string(game_id)).stem();
    if (app_stem.empty()) {
        LOG_ERROR("Cannot initialize texture folders for empty app path");
        return false;
    }

    export_folder = texture_folder / "export" / app_stem;
    import_folder = texture_folder / "import" / app_stem;

    refresh_available_textures();

    return true;
}

void TextureCache::cleanup() {
    texture_lookup.clear();
    texture_queue.items.clear();
    texture_queue.head = nullptr;
    sampler_lookup.clear();
    sampler_queue.items.clear();
    sampler_queue.head = nullptr;
    available_textures_hash.clear();
    exported_textures_hash.clear();
    current_info = nullptr;
    exporting_texture = false;
    importing_texture = false;
    imported_texture_raw_data.clear();
    imported_texture_decoded = nullptr;
    dds_descriptor = nullptr;
    loading_texture = {};
    export_dds_swap_rb = false;
    last_bound_sampler_index = 0;
}

void TextureCache::upload_texture(const SceGxmTexture &gxm_texture, MemState &mem) {
    R_PROFILE(__func__);

    const SceGxmTextureFormat fmt = gxm::get_format(gxm_texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(fmt);

    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV422 && gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR && gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        LOG_ERROR_ONCE("Unimplemented non-linear YUV422 texture (type 0x{:0X}), please report it to the developers.", fmt::underlying(gxm_texture.texture_type()));
        return;
    }

    const Ptr<const uint8_t> data(gxm_texture.data_addr << 2);
    const uint8_t *texture_data = data.get(mem);

    if (!texture_data) {
        return;
    }

    std::vector<uint8_t> texture_data_decompressed;
    std::vector<uint8_t> texture_pixels_lineared;

    const auto texture_type = gxm_texture.texture_type();
    const uint32_t block_width = gxm::get_block_size(base_format).first;
    const TextureLayout texture_layout = get_texture_layout(gxm_texture);

    for (uint32_t i = 0; i < texture_layout.face_count * texture_layout.level_count; i++) {
        const uint32_t face = i / texture_layout.level_count;
        const uint32_t mip_index = i % texture_layout.level_count;
        const TextureLevel &level = texture_layout.levels[mip_index];
        const uint32_t width = level.width;
        const uint32_t height = level.height;
        const uint32_t memory_height = level.rows;
        uint32_t pixels_per_stride = level.stride;
        const void *pixels = texture_data + face * texture_layout.face_size + level.offset;
        // More than 0 for a cube
        const int upload_type = texture_layout.face_count > 1 ? face + 1 : 0;

        // These change with the conversions below
        uint32_t bytes_per_pixel = (gxm::bits_per_pixel(base_format) + 7) / 8;
        SceGxmTextureBaseFormat upload_format = base_format;

        // The rows of a texture that is wider than its stride overlap, which no host API can read
        if (texture_type == SCE_GXM_TEXTURE_LINEAR_STRIDED && pixels_per_stride < width && block_width == 1 && !gxm::is_yuv_format(base_format)) {
            const uint32_t stride = gxm::get_stride_in_bytes(gxm_texture);
            const uint32_t row_size = width * bytes_per_pixel;
            texture_pixels_lineared.resize(row_size * height);
            for (uint32_t row = 0; row < height; row++)
                std::ranges::copy(std::span(static_cast<const uint8_t *>(pixels) + row * stride, row_size), texture_pixels_lineared.begin() + row * row_size);
            pixels = texture_pixels_lineared.data();
            pixels_per_stride = width;
        }

        // perform all needed conversions (formats not supported by modern GPUs)
        switch (base_format) {
        case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P8) {
                palette_texture_to_rgba_8(reinterpret_cast<uint32_t *>(texture_data_decompressed.data()),
                    static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, get_texture_palette(gxm_texture, mem));
            } else {
                palette_texture_to_rgba_4(reinterpret_cast<uint32_t *>(texture_data_decompressed.data()),
                    static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, get_texture_palette(gxm_texture, mem));
            }
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 4;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
            // Convert U8U3U3U2 to U8U8U8U8
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_U8U3U3U2_to_U8U8U8U8(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            bytes_per_pixel = 4;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 8);
            convert_u2f10f10f10_to_f16f16f16f16(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 8;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_x8u24_to_f32(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F32;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
            // Convert F32M to F32
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_f32m_to_f32(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F32;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            yuv420_texture_to_rgb(yuv_conversion_cache, texture_data_decompressed.data(),
                static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, level.space_width, level.space_height,
                base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3);
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 4;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            yuv422_texture_to_rgba(texture_data_decompressed.data(), static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 4;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        default:
            break;
        }

        const bool is_compressed = gxm::is_block_compressed_format(base_format);
        if (is_compressed && texture_layout.type != layout::Type::Swizzled)
            LOG_ERROR_ONCE("Unhandled compressed texture that isn't swizzled, please report it to the developers");

        if (texture_layout.type == layout::Type::Swizzled || (texture_layout.type == layout::Type::Tiled && !is_compressed)) {
            // Convert data to linear layout
            texture_pixels_lineared.resize(pixels_per_stride * memory_height * bytes_per_pixel);

            if (is_compressed) {
                // just unswizzle the blocks
                resolve_z_order_compressed_texture(base_format, texture_pixels_lineared.data(), pixels, pixels_per_stride, memory_height);
            } else {
                const layout::Image image{ texture_layout.type, pixels_per_stride, memory_height, pixels_per_stride, bytes_per_pixel };
                layout::to_linear(image, static_cast<const uint8_t *>(pixels), texture_pixels_lineared.data(), pixels_per_stride * bytes_per_pixel,
                    { 0, 0, pixels_per_stride, memory_height });
            }

            pixels = texture_pixels_lineared.data();
        }

        const bool is_etc = gxm::is_etc_format(base_format);
        if (gxm::is_pvrt_format(base_format) || (is_etc && !support_etc) || (gxm::is_bcn_format(base_format) && !support_dxt)) {
            // decompress the texture
            const int num_comp = is_etc ? 4 : gxm::get_num_components(base_format);
            texture_data_decompressed.resize(pixels_per_stride * memory_height * num_comp);
            decompress_compressed_texture(base_format, texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            upload_format = get_matching_decompressed_format(base_format);
        }

        const void *upload_pixels = pixels;
        SceGxmTextureBaseFormat gpu_format = upload_format;
        if (is_expanded_to_u8u8u8u8(base_format)) {
            // Only the upload is converted, exports keep the guest layout.
            texture_data_decompressed.resize(static_cast<size_t>(pixels_per_stride) * memory_height * 4);
            convert_to_u8u8u8u8(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            upload_pixels = texture_data_decompressed.data();
            gpu_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
        } else if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10 && has_low_alpha(fmt)) {
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_u10u10u10u2_to_u2u10u10u10(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            upload_pixels = texture_data_decompressed.data();
        } else if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10 && (fmt & SCE_GXM_TEXTURE_SWIZZLE_MASK) == SCE_GXM_TEXTURE_SWIZZLE3_RGB) {
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_f11f11f10_to_f10f11f11(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            upload_pixels = texture_data_decompressed.data();
        }

        upload_texture_impl(gpu_format, width, height, mip_index, upload_pixels, upload_type, pixels_per_stride);
        if (export_textures) {
            if (is_etc && support_etc) {
                // DDS has no ETC format, export the decoded texture
                texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
                decompress_compressed_texture(base_format, texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
                export_texture_impl(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, width, height, mip_index, texture_data_decompressed.data(), upload_type, pixels_per_stride);
            } else {
                export_texture_impl(upload_format, width, height, mip_index, pixels, upload_type, pixels_per_stride);
            }
        }
    }
}

// remove everything related to the sampler state
static constexpr TextureGxmDataRepr default_texture_mask = {
    0x981E0000,
    0xFFFFFFFF,
    0xFFFFFFFC,
    0xF3FFFFFF
};
static constexpr TextureGxmDataRepr strided_texture_mask = {
    0x9FFE0E06,
    0xFFFFFFFF,
    0xFFFFFFFC,
    0xF3FFFFFF
};

static TextureCacheKey make_texture_cache_key(const TextureGxmDataRepr &texture_repr, const MemState *address_space) {
    return { texture_repr[0], texture_repr[1], texture_repr[2], texture_repr[3],
        static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(address_space)) };
}

bool TextureCache::cache_and_bind_texture(const SceGxmTexture &gxm_texture, MemState &mem) {
    R_PROFILE(__func__);

    if (!gxm_texture.data_addr)
        return false;

    size_t index = 0;
    bool configure = false;
    bool upload = false;

    const Address texture_address = gxm_texture.data_addr << 2;
    const uint64_t texture_size = get_texture_size(gxm_texture);
    const uint64_t texture_end = uint64_t{ texture_address } + texture_size;
    if (texture_end > UINT32_MAX - (mem.host_page_size - 1)
        || (texture_address && !is_valid_addr_len(mem, texture_address, static_cast<uint32_t>(texture_size)))) {
        LOG_ERROR("Texture mip/face range is invalid: address 0x{:X}, size 0x{:X}", texture_address, texture_size);
        return false;
    }

    const auto base_format = gxm::get_base_format(gxm::get_format(gxm_texture));
    const uint32_t palette_size = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 ? 16 * sizeof(uint32_t)
        : base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P8                         ? 256 * sizeof(uint32_t)
                                                                                : 0;
    const uint64_t alias_generation = writable_memory_alias_generation(mem);
    const bool writable_alias = has_writable_memory_alias(mem, texture_address, static_cast<uint32_t>(texture_size))
        || (palette_size && has_writable_memory_alias(mem, gxm_texture.palette_addr << 6, palette_size));
    Address range_protect_begin = 0;
    Address range_protect_end = 0;

    // Try to find GXM texture in cache.
    int cached_gxm_texture_index = -1;
    TextureGxmDataRepr texture_repr = std::bit_cast<TextureGxmDataRepr>(gxm_texture);
    if (use_sampler_cache) {
        // remove the sampler state from the representation
        const TextureGxmDataRepr &mask = (gxm_texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) ? strided_texture_mask : default_texture_mask;
        for (int i = 0; i < 4; i++)
            texture_repr[i] &= mask[i];
    }
    const TextureCacheKey texture_key = make_texture_cache_key(texture_repr, &mem);
    auto gxm_it = texture_lookup.find(texture_key);
    if (gxm_it != texture_lookup.end())
        // we found the texture in the cache
        cached_gxm_texture_index = gxm_it->second->index;

    TextureCacheInfo *info;
    if (cached_gxm_texture_index == -1) {
        // Texture not found in cache.
        // get the least recently used texture, which info_list_head points to
        info = texture_queue.get_lru();
        index = info->index;
        if (info->texture_size > 0) {
            // Cache is full.
            LOG_WARN_ONCE("Texture cache is full. Starting to replace textures");
            texture_lookup.erase(make_texture_cache_key(std::bit_cast<TextureGxmDataRepr>(info->texture), info->address_space));
        }
        texture_lookup[texture_key] = info;

        configure = true;
        upload = true;
        info->texture_size = get_texture_size(gxm_texture);
        info->writable_alias_generation = alias_generation;
        // use the texture_repr representation, it contains everything we need and we can use it to erase the key
        // from texture_lookup later
        info->texture = std::bit_cast<SceGxmTexture>(texture_repr);
        info->address_space = &mem;

        // To prevent protecting too commonly accessed data that belongs to the page where the texture also resides
        // (for example, uniform buffer value and texture data got mixed, so page faults are triggered too many, it's not always good).
        // This works under the assumption that once this big enough texture decided to modify. It will have to modify either all of its data,
        // or replace with an entire new texture.
        bool should_use_hash = true;
        if (use_protect && !writable_alias && info->texture_size >= mem.host_page_size * 4) {
            range_protect_begin = align(gxm_texture.data_addr << 2, mem.host_page_size);
            range_protect_end = align_down((gxm_texture.data_addr << 2) + info->texture_size, mem.host_page_size);

            if (range_protect_end - range_protect_begin >= mem.host_page_size * 4) {
                should_use_hash = false;
            }
        }

        info->use_hash = should_use_hash;
        if (info->use_hash) {
            info->data_hash = hash_texture_data(gxm_texture, info->texture_size, static_cast<Address>(texture_end), static_cast<Address>(texture_end), mem);
            if (import_textures || export_textures)
                info->hash = hash_texture_nostride(gxm_texture, mem);
            else
                // the xor 1 is to make sure it won't be the same as hash_texture_nostride
                info->hash = info->data_hash ^ 1;
            info->hashed_generation = hash_generation;
        }
    } else {
        // Texture is cached.
        index = cached_gxm_texture_index;
        info = gxm_it->second;
        configure = false;
        const bool alias_changed = info->writable_alias_generation != alias_generation;
        info->writable_alias_generation = alias_generation;
        if (writable_alias && !info->use_hash) {
            // A different view can be modified without faulting this process's protected pages.
            info->use_hash = true;
            info->data_hash = hash_texture_data(gxm_texture, info->texture_size, static_cast<Address>(texture_end), static_cast<Address>(texture_end), mem);
            info->hash = (import_textures || export_textures) ? hash_texture_nostride(gxm_texture, mem) : info->data_hash ^ 1;
            info->hashed_generation = hash_generation;
            upload = true;
        } else if (info->use_hash && !writable_alias && !alias_changed && info->hashed_generation == hash_generation) {
            // already hashed and uploaded since guest memory last changed
            upload = false;
        } else if (info->use_hash) {
            info->hashed_generation = hash_generation;
            const uint64_t previous_hash = info->data_hash;
            info->data_hash = hash_texture_data(gxm_texture, info->texture_size, static_cast<Address>(texture_end), static_cast<Address>(texture_end), mem);
            if (import_textures || export_textures)
                info->hash = hash_texture_nostride(gxm_texture, mem);
            else
                info->hash = info->data_hash ^ 1;

            upload = previous_hash != info->data_hash;
        } else {
            range_protect_begin = align(gxm_texture.data_addr << 2, mem.host_page_size);
            range_protect_end = align_down((gxm_texture.data_addr << 2) + info->texture_size, mem.host_page_size);
            upload = info->dirty || alias_changed;
        }
    }
    if (!info->use_hash) {
        // Partial boundary pages are intentionally not protected; later mips may live there.
        const uint64_t previous_hash = info->data_hash;
        info->data_hash = hash_unprotected_texture_data(gxm_texture, info->texture_size, range_protect_begin, range_protect_end, mem);
        upload |= previous_hash != info->data_hash;
    }
    current_info = info;

    // Writes to the whole pages of a large texture are watched. The rest of it is hashed, because other data in the
    // same page, like uniform buffers, would cause too many page faults.
    const Address data = gxm_texture.data_addr << 2;
    const Address data_end = data + info->texture_size;
    Address watch_begin = align(data, mem.host_page_size);
    Address watch_end = align_down(data_end, mem.host_page_size);
    const bool is_watched = use_protect && data && watch_begin + 4 * mem.host_page_size <= watch_end;
    if (!is_watched)
        watch_begin = watch_end = data_end;
    if (info->address_space != &mem) {
        configure = true;
        upload = true;
        info->address_space = &mem;
    }

    if (is_watched && (configure || info->dirty)) {
        // The first write ends the watch. It starts before the memory is read, or a write in between would be lost
        info->dirty = false;
        add_protect(mem, watch_begin, watch_end - watch_begin, MemPerm::ReadOnly, [info, texture_repr](Address, bool) {
            if (memcmp(&info->texture, &texture_repr, sizeof(SceGxmTexture)) == 0) {
                info->dirty = true;
            }

            return true;
        });
        upload = true;
    }

    if (configure || info->hashed_generation != hash_generation) {
        const uint64_t memory_hash = hash_texture_data(gxm_texture, info->texture_size, watch_begin, watch_end, mem);
        upload |= memory_hash != info->memory_hash;
        info->memory_hash = memory_hash;
        info->hashed_generation = hash_generation;
    }

    if (gxm_texture.data_addr == 0) {
        upload = false;
    }

    if (upload && (import_textures || export_textures)) {
        const uint64_t hash = hash_texture_nostride(gxm_texture, mem);
        // A texture from a texture pack stays the same as long as its name does
        if (!configure && info->is_imported && hash == info->hash)
            upload = false;
        info->hash = hash;
    }

    importing_texture = false;
    if (upload && import_textures) {
        auto it = available_textures_hash.find(info->hash);
        if (it != available_textures_hash.end()) {
            importing_texture = true;
            loading_texture = it->second;
            // always configure for replacement texture (although it may have no effect)
            // the reason being that we may have two replacement textures for the same gxm identifier
            // with different dimensions, so we can't assume
            configure = true;
        }
    }

    if (upload && !importing_texture && info->is_imported)
        configure = true;

    select(index, gxm_texture);

    if (configure) {
        bool need_configure = true;

        if (importing_texture)
            need_configure = !import_configure_texture();

        if (need_configure) {
            configure_texture(gxm_texture);
            importing_texture = false;
            info->is_imported = false;
        }
    }
    if (upload) {
        if (export_textures && !importing_texture)
            export_select(gxm_texture);

        if (importing_texture)
            import_upload_texture();
        else
            upload_texture(gxm_texture, mem);

        upload_done();
        if (export_textures && !importing_texture)
            export_done();
        if (importing_texture)
            import_done();
    }
    importing_texture = false;

    // set the texture as the mru
    texture_queue.set_as_mru(info);

    // retrieve the appropriate sampler if needed
    if (use_sampler_cache)
        cache_and_bind_sampler(gxm_texture, false, info->is_imported ? info->mip_count > 1 : get_level_count(gxm_texture) > 1);
    return true;
}

int TextureCache::cache_and_bind_sampler(const SceGxmTexture &gxm_texture, bool no_linear, bool has_mipmaps) {
    uint32_t compact_repr = 0;
    if (gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        compact_repr = 0b01
            | (gxm_texture.vaddr_mode << 2)
            | (gxm_texture.uaddr_mode << 5)
            | (gxm_texture.mip_filter << 8)
            | (gxm_texture.min_filter << 9)
            | (gxm_texture.mag_filter << 11)
            | (gxm_texture.lod_bias << 13)
            | (gxm_texture.lod_min0 << 19)
            | (gxm_texture.lod_min1 << 21);
    } else {
        // has a special representation
        compact_repr = 0b11
            | (gxm_texture.vaddr_mode << 2)
            | (gxm_texture.uaddr_mode << 5)
            | (gxm_texture.mag_filter << 8);
    }

    compact_repr |= (static_cast<uint32_t>(no_linear) << 23);
    // anisotropic filtering is only applied to mipmapped textures
    compact_repr |= (static_cast<uint32_t>(has_mipmaps) << 24);
    compact_repr |= (static_cast<uint32_t>(!gxm_texture.normalize_mode) << 25);

    auto it = sampler_lookup.find(compact_repr);
    if (it != sampler_lookup.end()) {
        sampler_queue.set_as_mru(it->second);
        last_bound_sampler_index = it->second->index;
        return last_bound_sampler_index;
    }

    // we didn't find a matching sampler, create a new one
    SamplerCacheInfo *info = sampler_queue.get_lru();
    if (info->value != 0) {
        // the compact representation can never be 0, so we can erase the previous value
        sampler_lookup.erase(info->value);
    }

    sampler_queue.set_as_mru(info);
    sampler_lookup[compact_repr] = info;

    info->value = compact_repr;
    configure_sampler(info->index, gxm_texture, no_linear, has_mipmaps);
    last_bound_sampler_index = info->index;
    return last_bound_sampler_index;
}

} // namespace renderer

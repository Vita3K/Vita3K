#pragma once

#include <cstdint>
#include <gxm/types.h>
#include <util/align.h>

#include <array>
#include <cstring>
#include <utility>

namespace shader {

struct RenderVertUniformBlock {
    // What the position of a vertex is multiplied by for the host, with a viewport: x and y shrink to the viewport of
    // the host, which is larger by the guard band of a PS Vita (renderer::get_host_guard_band), x is mirrored for a
    // viewport of a negative width, and on OpenGL y also takes the flip. Without a viewport, the flip of OpenGL only.
    std::array<float, 4> viewport_flip;
    float viewport_flag;
    // The size of the render target in pixels, which are the units of the positions without a viewport
    float screen_width;
    float screen_height;
    float z_offset;
    float z_scale;
    float unclamped_depth = 0.0f;
    // The x and y of the viewport of the Vita (a negative scale mirrors), in pixels of the surface, where a Vita snaps
    // vertices
    float viewport_x_offset = 0.0f;
    float viewport_y_offset = 0.0f;
    float viewport_x_scale = 1.0f;
    float viewport_y_scale = 1.0f;
    // How many units of the positions a pixel takes: with a viewport 2 with MSAA and no downscale, where the surface is
    // twice as large, and 1 without a viewport
    float units_per_pixel = 1.0f;
    // Not 0 when triangles are drawn as the points of their corners (SCE_GXM_POLYGON_MODE_TRIANGLE_POINT): the side of
    // the square a Vita draws for each corner, which is the width of the points and lines, in pixels of the host
    float corner_size = 0.0f;
};

// used internally to identify the field by the shader recompiler
// it is put next to the RenderVertUniformBlock so we don't forget to update both fields every time
enum VertUniformFieldId : uint32_t {
    VERT_UNIFORM_viewport_flip,
    VERT_UNIFORM_viewport_flag,
    VERT_UNIFORM_screen_width,
    VERT_UNIFORM_screen_height,
    VERT_UNIFORM_z_offset,
    VERT_UNIFORM_z_scale,
    VERT_UNIFORM_unclamped_depth,
    VERT_UNIFORM_viewport_x_offset,
    VERT_UNIFORM_viewport_y_offset,
    VERT_UNIFORM_viewport_x_scale,
    VERT_UNIFORM_viewport_y_scale,
    VERT_UNIFORM_units_per_pixel,
    VERT_UNIFORM_corner_size
};

struct RenderFragUniformBlock {
    float back_disabled;
    float front_disabled;
    float writing_mask;
    float use_raw_image;
    float res_multiplier;
    float is_srgb;
    float surface_lod;
    uint32_t surface_mask;
    float cast_sampler_mask = 0.0f;
    float cast_phase_mask = 0.0f;
    float inv_frag_width = 1.0f;
    float inv_frag_height = 1.0f;
};

enum FragUniformFieldId : uint32_t {
    FRAG_UNIFORM_back_disabled,
    FRAG_UNIFORM_front_disabled,
    FRAG_UNIFORM_writing_mask,
    FRAG_UNIFORM_use_raw_image,
    FRAG_UNIFORM_res_multiplier,
    FRAG_UNIFORM_is_srgb,
    FRAG_UNIFORM_surface_lod,
    FRAG_UNIFORM_surface_mask,
    FRAG_UNIFORM_cast_sampler_mask,
    FRAG_UNIFORM_cast_phase_mask,
    FRAG_UNIFORM_inv_frag_width,
    FRAG_UNIFORM_inv_frag_height
};

template <typename T>
struct UniformBlockExtended {
    T base_block;

    uintptr_t buffer_addresses[SCE_GXM_REAL_MAX_UNIFORM_BUFFER] = {};
    std::pair<float, float> viewport_ratio[SCE_GXM_MAX_TEXTURE_UNITS] = {};
    std::pair<float, float> viewport_offset[SCE_GXM_MAX_TEXTURE_UNITS] = {};
    bool changed = false;
    uint16_t buffer_count = 0;
    uint16_t texture_count = 0;
    uint16_t cast_sampler_bits = 0;
    uint16_t cast_phase_bits = 0;

    void set_cast_sampler_bit(int idx, bool is_cast, bool phase_hi) {
        const uint16_t bit = uint16_t(1u << idx);
        const uint16_t new_bits = is_cast ? cast_sampler_bits | bit : cast_sampler_bits & ~bit;
        const uint16_t new_phase = is_cast && phase_hi ? cast_phase_bits | bit : cast_phase_bits & ~bit;
        if (new_bits != cast_sampler_bits || new_phase != cast_phase_bits) {
            changed = true;
            cast_sampler_bits = new_bits;
            cast_phase_bits = new_phase;
        }
    }

    void set_buffer_count(uint16_t new_buffer_count) {
        if (new_buffer_count == buffer_count)
            return;

        changed = true;
        buffer_count = new_buffer_count;
    }

    void set_texture_count(uint16_t new_texture_count) {
        if (new_texture_count == texture_count)
            return;

        changed = true;
        texture_count = new_texture_count;
    }

    void set_buffer_address(int idx, uintptr_t buffer_address) {
        if (buffer_addresses[idx] != buffer_address) {
            changed = true;
            buffer_addresses[idx] = buffer_address;
        }
    }

    static constexpr uint32_t get_buffer_addresses_offset(uint16_t buffer_count, uint16_t texture_count) {
        return align(sizeof(T), 8);
    }

    void set_viewport_ratio(int idx, const std::pair<float, float> &ratio) {
        if (viewport_ratio[idx] != ratio) {
            changed = true;
            viewport_ratio[idx] = ratio;
        }
    }

    static uint32_t get_viewport_ratio_offset(uint16_t buffer_count, uint16_t texture_count) {
        return get_buffer_addresses_offset(buffer_count, texture_count) + buffer_count * sizeof(uint64_t);
    }

    void set_viewport_offset(int idx, const std::pair<float, float> &offset) {
        if (viewport_offset[idx] != offset) {
            changed = true;
            viewport_offset[idx] = offset;
        }
    }

    static uint32_t get_viewport_offset_offset(uint16_t buffer_count, uint16_t texture_count) {
        return get_viewport_ratio_offset(buffer_count, texture_count) + texture_count * sizeof(std::pair<float, float>);
    }

    static constexpr uint32_t get_size(const uint16_t buffer_count, const uint16_t texture_count) {
        uint32_t size = align(sizeof(T), 8);
        size += buffer_count * sizeof(uint64_t);
        size += texture_count * 4 * sizeof(uint32_t);
        return size;
    }

    uint32_t get_size() {
        return get_size(buffer_count, texture_count);
    }

    static constexpr uint32_t get_max_size() {
        return get_size(SCE_GXM_REAL_MAX_UNIFORM_BUFFER, SCE_GXM_MAX_TEXTURE_UNITS);
    }

    void copy_to(uint8_t *buffer) {
        memcpy(buffer, &base_block, sizeof(T));
        buffer += align(sizeof(T), 8);

        // buffer addresses
        memcpy(buffer, buffer_addresses, buffer_count * sizeof(uint64_t));
        buffer += buffer_count * sizeof(uint64_t);

        // texture viewport fields
        memcpy(buffer, viewport_ratio, texture_count * sizeof(viewport_ratio[0]));
        buffer += texture_count * sizeof(viewport_ratio[0]);
        memcpy(buffer, viewport_offset, texture_count * sizeof(viewport_offset[0]));

        changed = false;
    }
};

using RenderVertUniformBlockExtended = UniformBlockExtended<RenderVertUniformBlock>;
using RenderFragUniformBlockExtended = UniformBlockExtended<RenderFragUniformBlock>;

} // namespace shader

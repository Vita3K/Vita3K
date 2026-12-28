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
#include <renderer/gl/functions.h>
#include <renderer/gl/surface_cache.h>
#include <renderer/gl/types.h>
#include <renderer/surface_tracking.h>
#include <util/log.h>

#include <array>
#include <chrono>
#include <cmath>

namespace renderer::gl {

static constexpr std::uint64_t CASTED_UNUSED_TEXTURE_PURGE_SECS = 40;

void generate_surface_mipmaps(GLuint texture, float res_multiplier) {
    glBindTexture(GL_TEXTURE_2D, texture);

    // An sRGB surface given a mipmapped filter with a clamped last level samples as black on AMD
    // (Killzone: Mercenary's menus), so its sampling state is left alone
    static const bool is_amd = is_amd_driver();
    GLint internal_format = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal_format);
    if (is_amd && internal_format == GL_SRGB8_ALPHA8) {
        GLint immutable = GL_FALSE;
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
        // a respecified surface is left with its base level only
        if (!immutable)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(std::ceil(std::log2(res_multiplier))));
        glGenerateMipmap(GL_TEXTURE_2D);
        return;
    }

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(std::ceil(std::log2(res_multiplier))));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D);
}

static constexpr GLenum SAMPLING_PARAMETERS[] = { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T,
    GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A };
using SamplingParameters = std::array<GLint, std::size(SAMPLING_PARAMETERS)>;

// of the texture bound to the active unit
static SamplingParameters get_sampling_parameters() {
    SamplingParameters values;
    for (std::size_t i = 0; i < values.size(); i++)
        glGetTexParameteriv(GL_TEXTURE_2D, SAMPLING_PARAMETERS[i], &values[i]);
    return values;
}

static void set_sampling_parameters(const SamplingParameters &values) {
    for (std::size_t i = 0; i < values.size(); i++)
        glTexParameteri(GL_TEXTURE_2D, SAMPLING_PARAMETERS[i], values[i]);
}

GLSurfaceCache::GLSurfaceCache() = default;

void GLSurfaceCache::cleanup() {
    color_surface_textures.clear();
    scene_color_address = 0;
    srgb_copies.clear();
    gamma_samplings.clear();

    for (auto &ds : depth_stencil_textures) {
        ds.gl_texture.cleanup();
        ds.flags = GLSurfaceCacheInfo::FLAG_FREE;
        ds.width = 0;
        ds.height = 0;
    }
    for (DepthCopy &copy : depth_copies) {
        copy.texture.cleanup();
        copy.width = 0;
        copy.height = 0;
    }

    framebuffer_array.clear();
    raw_to_float_view.clear();
    srgb_views.clear();
    depth_scale_framebuffers.cleanup();

    typeless_copy_buffer.cleanup();
    typeless_copy_buffer_size = 0;
    srgb_flush_pbo.cleanup();
    srgb_flush_pbo_size = 0;
    pending_srgb_flush.clear();

    last_use_color_surface_index.clear();
    last_use_depth_stencil_surface_index.clear();
    target = nullptr;
}

void GLSurfaceCache::do_typeless_copy(const GLuint dest_texture, const GLuint source_texture, const GLenum dest_internal,
    const GLenum dest_upload_format, const GLenum dest_type, const int dest_bpp, const GLenum source_format, const GLenum source_type,
    const int source_bpp, const int dest_x, const int y, const int source_texture_width, const int dest_width, const int height) {
    const int start_byte = dest_x * dest_bpp;
    const int source_x = start_byte / source_bpp;
    const int skip_pixels = (start_byte - source_x * source_bpp) / dest_bpp;
    int source_width = std::min((start_byte + dest_width * dest_bpp + source_bpp - 1) / source_bpp - source_x, source_texture_width - source_x);

    glBindTexture(GL_TEXTURE_2D, dest_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, dest_internal, dest_width, height, 0, dest_upload_format, dest_type, nullptr);
    // read whole dest pixels, so that the packed rows are as long as the unpacked ones
    if (dest_bpp > source_bpp)
        source_width -= source_width % (dest_bpp / source_bpp);
    if (source_width <= 0)
        return;

    const int row_length = source_width * source_bpp / dest_bpp;
    // the skipped pixels are read from the buffer offset, so that the end of a row is the start of the next one
    const int copy_width = (dest_width <= row_length) ? dest_width : row_length - skip_pixels;
    if (copy_width <= 0)
        return;
    const std::size_t copy_size = static_cast<std::size_t>(source_width) * source_bpp * height;
    const std::size_t skip_size = static_cast<std::size_t>(skip_pixels) * dest_bpp;
    // the skipped bytes are less than a source pixel
    const std::size_t tail_size = skip_size != 0 ? static_cast<std::size_t>(source_bpp) : 0;

    if (!typeless_copy_buffer[0]) {
        if (!typeless_copy_buffer.init(glGenBuffers, glDeleteBuffers)) {
            LOG_ERROR("Unable to initialize a typeless copy buffer");
            return;
        }
    }

    if (copy_size + tail_size > typeless_copy_buffer_size) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, typeless_copy_buffer[0]);
        glBufferData(GL_PIXEL_PACK_BUFFER, copy_size + tail_size, nullptr, GL_STATIC_COPY);

        typeless_copy_buffer_size = copy_size + tail_size;
    }

    GLint pack_alignment, unpack_alignment;
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack_alignment);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_alignment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, typeless_copy_buffer[0]);
    glGetTextureSubImage(source_texture, 0, source_x, y, 0, source_width, height, 1, source_format, source_type, static_cast<GLsizei>(copy_size), nullptr);
    if (skip_size != 0) {
        // the last column of the last row holds the start of the next stored row
        GLint source_height = 0;
        glGetTextureLevelParameteriv(source_texture, 0, GL_TEXTURE_HEIGHT, &source_height);
        if (y + height < source_height) {
            glGetTextureSubImage(source_texture, 0, source_x, y + height, 0, 1, 1, 1, source_format, source_type, static_cast<GLsizei>(tail_size), reinterpret_cast<void *>(copy_size));
        } else {
            // past the last row of the surface
            const GLubyte zero = 0;
            glClearBufferSubData(GL_PIXEL_PACK_BUFFER, GL_R8, static_cast<GLintptr>(copy_size), static_cast<GLsizeiptr>(skip_size), GL_RED, GL_UNSIGNED_BYTE, &zero);
        }
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, GL_NONE);

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, typeless_copy_buffer[0]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, copy_width, height, dest_upload_format, dest_type, reinterpret_cast<const void *>(skip_size));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, GL_NONE);

    glPixelStorei(GL_PACK_ALIGNMENT, pack_alignment);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_alignment);
}

GLuint GLSurfaceCache::retrieve_color_surface_texture_handle(State &state, MemState &mem, std::uint16_t width, std::uint16_t height, const std::uint32_t pixel_stride,
    const SceGxmColorBaseFormat base_format, Ptr<void> address, SurfaceTextureRetrievePurpose purpose, std::uint32_t &swizzle,
    bool srgb, Address surface) {
    // Create the key to access the cache struct
    const std::uint64_t key = address.address();

    const uint32_t original_width = width;
    const uint32_t original_height = height;

    width = static_cast<uint16_t>(width * state.res_multiplier);
    height = static_cast<uint16_t>(height * state.res_multiplier);

    // The closest surface that starts at or below the address, unless the one to sample is known
    auto ite = surface ? color_surface_textures.find(surface) : color_surface_textures.lower_bound(key);
    bool invalidated = false;

    bool overlap = false;
    if (ite != color_surface_textures.end()) {
        // if the surface found does not overlap the surface we want, it's useless to look at it
        overlap = (ite->first + ite->second->total_bytes) > key;
    }

    if (!overlap && purpose != SurfaceTextureRetrievePurpose::WRITING) {
        // not part of a surface, let the texture cache handle it
        return 0;
    }

    // A surface sampled with its own format has the components of its image
    const bool samples_own_format = overlap && purpose != SurfaceTextureRetrievePurpose::WRITING && base_format == ite->second->format;
    const SceGxmColorBaseFormat image_format = get_image_format(static_cast<SceGxmColorFormat>(base_format | (samples_own_format ? ite->second->swizzle : swizzle)));
    GLenum surface_internal_format = color::translate_internal_format(image_format);
    GLenum surface_upload_format = color::translate_format(image_format);
    GLenum surface_data_type = color::translate_type(image_format);

    // gamma corrected writes are encoded by the hardware into an sRGB surface
    const bool write_srgb = purpose == SurfaceTextureRetrievePurpose::WRITING && srgb && support_srgb_decode && surface_internal_format == GL_RGBA8;
    if (write_srgb)
        surface_internal_format = GL_SRGB8_ALPHA8;

    std::size_t bytes_per_stride = pixel_stride * color::bytes_per_pixel(base_format);
    std::size_t total_surface_size = bytes_per_stride * original_height;

    if (overlap) {
        GLColorSurfaceCacheInfo &info = *ite->second;
        auto used_iterator = std::ranges::find(last_use_color_surface_index, ite->first);
        const SceGxmColorBaseFormat stored_format = info.image_format();

        if (purpose != SurfaceTextureRetrievePurpose::WRITING
            && (base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8 || info.format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8
                || base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2 || info.format == SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2
                || stored_format != info.format)
            && base_format != info.format)
            // the texture has 8 bits for each component, unlike guest memory
            return 0;

        // A copy would keep the component order of the texture. With surface sync guest memory has the right one.
        if (purpose != SurfaceTextureRetrievePurpose::WRITING && base_format != info.format
            && GLState::can_store_surfaces && !state.disable_surface_sync
            && !holds_guest_bits(static_cast<SceGxmColorFormat>(info.format | info.swizzle), HostPixels::Guest))
            return 0;

        // There are four situations I think of:
        // 1. Different base address, lookup for write, in this case, if the cached surface range contains the given address, then
        // probably this cached surface has already been freed GPU-wise. So erase.
        // 2. Same base address, but width and height change to be larger, or format change if write. Remake a new one for both read and write situation.
        // 3. Out of cache range. In write case, create a new one, in read case, lul
        // 4. Read situation with smaller width and height, probably need to extract the needed region out.
        // The last row of the region ends at its width, not a whole stride later: a region in the bottom right
        // corner of the surface (an atlas tile, for example) ends exactly where the surface ends
        const std::size_t region_end = original_height ? bytes_per_stride * (original_height - 1) + original_width * color::bytes_per_pixel(base_format) : 0;
        // A texture reading the second half of the stored pixels (Uncharted's normals in its G-buffer)
        // goes past the surface by less than a stored pixel on its last row
        const std::size_t stored_bpp = color::bytes_per_pixel(info.format);
        const std::size_t read_overrun = (purpose != SurfaceTextureRetrievePurpose::WRITING && stored_bpp > color::bytes_per_pixel(base_format)) ? stored_bpp - 1 : 0;
        bool addr_in_range_of_cache = ((key + region_end) <= (ite->first + info.total_bytes + read_overrun));
        const bool cache_probably_freed = ((ite->first != key) && addr_in_range_of_cache && (purpose == SurfaceTextureRetrievePurpose::WRITING));
        // below 1x two guest sizes can have the same host size
        const bool surface_extent_changed = (info.original_width < original_width) || (info.original_height < original_height);
        bool surface_stat_changed = false;

        if (ite->first == key) {
            if (purpose == SurfaceTextureRetrievePurpose::WRITING) {
                surface_stat_changed = surface_extent_changed || (base_format != info.format) || (image_format != stored_format) || ((write_srgb != info.srgb) && !info.gl_srgb_view[0]);
                if (!surface_stat_changed && (write_srgb != info.srgb)) {
                    // the sRGB view takes the new encoding, the ping-pong copy must decode like it
                    info.srgb = write_srgb;
                    info.gl_ping_pong_texture.cleanup();
                    info.is_ping_pong_dirty = true;
                }
            } else {
                // If the extent changed but format is not the same, then the probability of it being a cast is high
                // Growing replaces the textures, which the framebuffer of the scene drawing to it still uses
                surface_stat_changed = surface_extent_changed && (base_format == info.format) && (ite->first != scene_color_address);
            }
        }

        if (cache_probably_freed) {
            erase_framebuffers_for_color(info);
            // Clear out. We will recreate later
            release_srgb_copies(info);
            state.surface_writes.remove_image(static_cast<Address>(ite->first));
            color_surface_textures.erase(ite);
            invalidated = true;
        } else if (surface_stat_changed) {
            // Remake locally to avoid making changes to framebuffer array
            uint16_t prev_width = info.width;
            uint16_t prev_height = info.height;
            // only the sRGB encoding changed, the stored bytes stay valid
            const bool keep_content = !surface_extent_changed && (base_format == info.format) && (image_format == stored_format) && (purpose == SurfaceTextureRetrievePurpose::WRITING);
            const bool switched_to_srgb = keep_content && write_srgb && !info.srgb;
            // pixels of another size can't be copied
            const bool same_pixel_size = color::bytes_per_pixel_in_gl_storage(image_format) == color::bytes_per_pixel_in_gl_storage(stored_format);
            info.width = width;
            info.height = height;
            info.original_width = original_width;
            info.original_height = original_height;
            info.pixel_stride = pixel_stride;
            info.format = base_format;
            info.total_bytes = total_surface_size;
            info.flags = 0;
            if (purpose == SurfaceTextureRetrievePurpose::WRITING)
                info.srgb = write_srgb;
            else if (info.srgb)
                // a read keeps the encoding the surface was written with
                surface_internal_format = GL_SRGB8_ALPHA8;
            info.is_mipmap_dirty = true;

            bool store_rawly = false;
            const bool keeps_pixels = (same_pixel_size && surface_extent_changed && prev_width <= info.width && prev_height <= info.height) || keep_content;

            auto remake_and_apply_filters = [&](GLuint bind_texture_id) {
                if (keeps_pixels) {
                    // a surface whose encoding changed can also be smaller, keep what overlaps
                    const GLsizei copy_width = std::min<GLsizei>(prev_width, info.width);
                    const GLsizei copy_height = std::min<GLsizei>(prev_height, info.height);
                    GLuint temp_texture;
                    glGenTextures(1, &temp_texture);
                    glBindTexture(GL_TEXTURE_2D, temp_texture);
                    glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, prev_width, prev_height, 0, surface_upload_format, surface_data_type, nullptr);

                    if (!store_rawly) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    }
                    glCopyImageSubData(bind_texture_id, GL_TEXTURE_2D, 0, 0, 0, 0, temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, prev_width, prev_height, 1);

                    glBindTexture(GL_TEXTURE_2D, bind_texture_id);
                    glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, width, height, 0, surface_upload_format, surface_data_type, nullptr);

                    if (!store_rawly) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    }
                    glCopyImageSubData(temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, bind_texture_id, GL_TEXTURE_2D, 0, 0, 0, 0, copy_width, copy_height, 1);

                    glDeleteTextures(1, &temp_texture);
                } else {
                    glBindTexture(GL_TEXTURE_2D, bind_texture_id);
                    glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, width, height, 0, surface_upload_format, surface_data_type, nullptr);

                    if (!store_rawly) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    }
                }
            };

            if (info.gl_expected_read_texture_view[0]) {
                remake_and_apply_filters(info.gl_ping_pong_texture[0]);
            }

            if (state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format)) {
                surface_internal_format = color::get_raw_store_internal_type(base_format);
                surface_upload_format = color::get_raw_store_upload_format_type(base_format);
                surface_data_type = color::get_raw_store_upload_data_type(base_format);

                store_rawly = true;
            }

            // This handles some situation where game may stores texture in a larger texture then rebind it
            if (info.gl_float_view[0] || (store_rawly && glTextureView) || info.gl_srgb_view[0] || can_view_as_srgb(surface_internal_format)) {
                GLuint temp_texture = 0;
                const GLsizei copy_width = std::min<GLsizei>(prev_width, info.width);
                const GLsizei copy_height = std::min<GLsizei>(prev_height, info.height);
                if (keeps_pixels) {
                    glGenTextures(1, &temp_texture);
                    glBindTexture(GL_TEXTURE_2D, temp_texture);
                    glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, prev_width, prev_height, 0, surface_upload_format, surface_data_type, nullptr);
                    // copies need complete textures
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glCopyImageSubData(info.gl_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, prev_width, prev_height, 1);
                }
                // the texture units only get synced when the game sets them, the ones bound to the old textures get the new ones
                const std::array<GLuint, 3> old_textures = { info.gl_texture[0], info.gl_srgb_view[0], info.gl_float_view[0] };
                struct BoundUnit {
                    GLuint unit;
                    std::size_t texture;
                    SamplingParameters parameters;
                    GLint srgb_decode;
                };
                std::vector<BoundUnit> bound_units;
                GLint active_unit = GL_TEXTURE0;
                glGetIntegerv(GL_ACTIVE_TEXTURE, &active_unit);
                for (GLuint unit = 0; unit < SCE_GXM_MAX_TEXTURE_UNITS * 2; unit++) {
                    glActiveTexture(GL_TEXTURE0 + unit);
                    GLint bound = 0;
                    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
                    for (std::size_t i = 0; i < old_textures.size(); i++) {
                        if (bound != 0 && static_cast<GLuint>(bound) == old_textures[i]) {
                            GLint srgb_decode = GL_DECODE_EXT;
                            if (support_srgb_decode)
                                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SRGB_DECODE_EXT, &srgb_decode);
                            bound_units.push_back({ unit, i, get_sampling_parameters(), srgb_decode });
                        }
                    }
                }
                glActiveTexture(active_unit);

                erase_framebuffers_for_color(info);
                release_srgb_copies(info);
                info.gl_float_view.cleanup();
                info.gl_srgb_view.cleanup();
                info.gl_texture.cleanup();
                info.gl_texture.init(glGenTextures, glDeleteTextures);
                allocate_color_storage(info, store_rawly, surface_internal_format, surface_upload_format, surface_data_type, state.res_multiplier);
                if (temp_texture) {
                    // the part past the old extent starts from zero like a new surface
#ifdef __ANDROID__
                    const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(width) * height * 16);
                    glBindTexture(GL_TEXTURE_2D, info.gl_texture[0]);
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, surface_upload_format, surface_data_type, zeros.data());
#else
                    glClearTexImage(info.gl_texture[0], 0, surface_upload_format, surface_data_type, nullptr);
#endif
                    glCopyImageSubData(temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, info.gl_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, copy_width, copy_height, 1);
                    glDeleteTextures(1, &temp_texture);
                    uncleared_color_textures.erase(info.gl_texture[0]);
                }

                const std::array<GLuint, 3> new_textures = { info.gl_texture[0], info.gl_srgb_view[0], info.gl_float_view[0] };
                for (const BoundUnit &bound : bound_units) {
                    glActiveTexture(GL_TEXTURE0 + bound.unit);
                    glBindTexture(GL_TEXTURE_2D, new_textures[bound.texture] ? new_textures[bound.texture] : new_textures[0]);
                    set_sampling_parameters(bound.parameters);
                    if (support_srgb_decode)
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SRGB_DECODE_EXT, bound.srgb_decode);
                }
                glActiveTexture(active_unit);
            } else {
                remake_and_apply_filters(info.gl_texture[0]);
                if (!keeps_pixels) {
                    // The next framebuffer starts it from zero like a new surface
                    erase_framebuffers_for_color(info);
                    uncleared_color_textures.insert(info.gl_texture[0]);
                }
            }

            if (info.gl_ping_pong_texture[0]) {
                remake_and_apply_filters(info.gl_ping_pong_texture[0]);
            }

            if (switched_to_srgb)
                pending_srgb_flush.insert(info.gl_texture[0]);

            release_srgb_copies(info);
            info.casted_textures.clear();

            if (purpose == SurfaceTextureRetrievePurpose::WRITING)
                addr_in_range_of_cache = true;
        }
        if (!cache_probably_freed) {
            if (purpose == SurfaceTextureRetrievePurpose::WRITING)
                info.swizzle = swizzle;
            else if (purpose != SurfaceTextureRetrievePurpose::WRITING)
                swizzle = info.swizzle;
        }
        if (!addr_in_range_of_cache) {
            if (purpose == SurfaceTextureRetrievePurpose::WRITING) {
                invalidated = true;
            }
        } else if (purpose != SurfaceTextureRetrievePurpose::WRITING) {
            // If we read and it's still in range
            if (last_use_color_surface_index.empty() || last_use_color_surface_index.back() != ite->first) {
                if (used_iterator != last_use_color_surface_index.end()) {
                    last_use_color_surface_index.erase(used_iterator);
                }
                last_use_color_surface_index.push_back(ite->first);
            }

            const auto prepare_sampling = [&](GLuint texture) {
                if ((purpose == SurfaceTextureRetrievePurpose::SAMPLING) && (state.res_multiplier > 1.0f) && !color::is_write_surface_non_linearity_filtering(base_format)) {
                    // earlier draws may have written the surface through image stores
                    if (state.features.should_use_shader_interlock())
                        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
                    // mips of an sRGB surface are averaged in the color space it is sampled in
                    if (support_srgb_decode) {
                        glBindTexture(GL_TEXTURE_2D, texture);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SRGB_DECODE_EXT, srgb ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);
                    }
                    generate_surface_mipmaps(texture, state.res_multiplier);
                }
                return texture;
            };

            bool castable = (info.pixel_stride == pixel_stride);

            std::size_t bytes_per_pixel_requested = color::bytes_per_pixel(base_format);
            std::size_t bytes_per_pixel_in_store = color::bytes_per_pixel(info.format);

            // Check if castable. Technically the income format should be texture format, but this is for easier logic.
            // When it's required. I may change :p
            if (base_format != info.format) {
                if (bytes_per_pixel_requested > bytes_per_pixel_in_store) {
                    castable = (((bytes_per_pixel_requested % bytes_per_pixel_in_store) == 0) && (info.pixel_stride % pixel_stride == 0) && ((info.pixel_stride / pixel_stride) == (bytes_per_pixel_requested / bytes_per_pixel_in_store)));
                } else {
                    castable = (((bytes_per_pixel_in_store % bytes_per_pixel_requested) == 0) && (pixel_stride % info.pixel_stride == 0) && ((pixel_stride / info.pixel_stride) == (bytes_per_pixel_in_store / bytes_per_pixel_requested)));
                }

                if (castable) {
                    // Check if the GL implementation actually store raw like this (a safe check)
                    if ((bytes_per_pixel_requested != color::bytes_per_pixel_in_gl_storage(base_format)) || (bytes_per_pixel_in_store != color::bytes_per_pixel_in_gl_storage(info.format))) {
                        LOG_ERROR("One or both two surface formats requested=0x{:X} and inStore=0x{:X} does not support bit-casting. Please report to developers!",
                            fmt::underlying(base_format), fmt::underlying(info.format));

                        return 0;
                    }
                } else {
                    LOG_ERROR_ONCE("Two surface formats requested=0x{:X} and inStore=0x{:X} are not castable!", fmt::underlying(base_format), fmt::underlying(info.format));
                    return 0;
                }
            }

            if (castable) {
                const std::size_t data_delta = address.address() - ite->first;
                std::size_t start_sourced_line = static_cast<size_t>((data_delta / bytes_per_stride) * state.res_multiplier);
                const std::size_t row_byte_offset = data_delta % bytes_per_stride;
                std::size_t start_x = 0;
                if (bytes_per_pixel_in_store > bytes_per_pixel_requested) {
                    const std::size_t src_x_unscaled = row_byte_offset / bytes_per_pixel_in_store;
                    const std::size_t sub_dest_x = (row_byte_offset % bytes_per_pixel_in_store) / bytes_per_pixel_requested;
                    start_x = static_cast<size_t>(src_x_unscaled * state.res_multiplier) * (bytes_per_pixel_in_store / bytes_per_pixel_requested) + sub_dest_x;
                } else {
                    start_x = static_cast<size_t>(row_byte_offset / bytes_per_pixel_requested * state.res_multiplier);
                }

                if (static_cast<std::uint16_t>(start_sourced_line + height) > info.height) {
                    LOG_ERROR("Trying to present non-existen segment in cached color surface!");
                    return 0;
                }

                if (start_x * bytes_per_pixel_requested >= info.width * bytes_per_pixel_in_store) {
                    LOG_ERROR("Trying to present a segment right of the cached color surface!");
                    return 0;
                }
                // the part of the region past the right edge of the surface is not copied
                const GLsizei copy_width = std::min<GLsizei>(width, static_cast<GLsizei>(info.width) - static_cast<GLsizei>(start_x));

                if ((start_sourced_line != 0) || (start_x != 0) || (info.width != width) || (info.height != height) || (info.format != base_format)) {
                    std::uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                                                     .count();

                    std::vector<std::unique_ptr<GLCastedTexture>> &casted_vec = info.casted_textures;

                    // the Vita writes the render target to memory at the end of the scene,
                    // so reading it while rendering to it gives what it had at the start
                    GLuint source_texture = info.gl_texture[0];
                    if (ite->first == scene_color_address) {
                        if (!info.scene_start_texture[0])
                            save_scene_start(info);
                        if (info.scene_start_texture[0])
                            source_texture = info.scene_start_texture[0];
                    }

                    GLenum source_format, source_data_type = 0;

                    const bool source_stored_rawly = state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(info.format);
                    if (source_stored_rawly) {
                        source_format = color::get_raw_store_upload_format_type(info.format);
                        source_data_type = color::get_raw_store_upload_data_type(info.format);
                    } else {
                        source_format = color::translate_format(stored_format);
                        source_data_type = color::translate_type(stored_format);
                    }

                    if ((base_format != info.format) || (info.height != height) || (info.width != width) || (ite->first != address.address())) {
                        // Look in cast cache and grab one. The cache really does not store immediate grab on now, but rather to reduce the synchronization in the pipeline (use different texture)
                        for (std::size_t i = 0; i < casted_vec.size();) {
                            if ((casted_vec[i]->cropped_height == height) && (casted_vec[i]->cropped_width == width) && (casted_vec[i]->cropped_y == start_sourced_line) && (casted_vec[i]->cropped_x == start_x) && (casted_vec[i]->format == base_format)) {
                                glBindTexture(GL_TEXTURE_2D, casted_vec[i]->texture[0]);

                                if ((!source_stored_rawly || !glGetTextureSubImage) && color::bytes_per_pixel_in_gl_storage(base_format) == color::bytes_per_pixel_in_gl_storage(info.format)) {
                                    glCopyImageSubData(source_texture, GL_TEXTURE_2D, 0, static_cast<GLint>(start_x), static_cast<GLint>(start_sourced_line), 0, casted_vec[i]->texture[0], GL_TEXTURE_2D,
                                        0, 0, 0, 0, copy_width, height, 1);
                                } else {
                                    do_typeless_copy(casted_vec[i]->texture[0], source_texture, surface_internal_format, surface_upload_format,
                                        surface_data_type, static_cast<int>(bytes_per_pixel_requested), source_format, source_data_type, static_cast<int>(bytes_per_pixel_in_store),
                                        static_cast<int>(start_x), static_cast<int>(start_sourced_line), info.width, width, height);
                                }

                                casted_vec[i]->last_used_time = current_time;
                                return prepare_sampling(casted_vec[i]->texture[0]);
                            } else {
                                if (current_time - info.casted_textures[i]->last_used_time >= CASTED_UNUSED_TEXTURE_PURGE_SECS) {
                                    srgb_copies.erase(casted_vec[i]->texture[0]);
                                    casted_vec.erase(casted_vec.begin() + i);
                                    continue;
                                }
                            }

                            i++;
                        }
                    }

                    // Try to crop + cast
                    std::unique_ptr<GLCastedTexture> casted_info_unq = std::make_unique<GLCastedTexture>();
                    GLCastedTexture &casted_info = *casted_info_unq;

                    if (!casted_info.texture.init(glGenTextures, glDeleteTextures)) {
                        LOG_ERROR("Failed to initialise cast color surface texture!");
                        return 0;
                    }

                    glBindTexture(GL_TEXTURE_2D, casted_info.texture[0]);

                    if ((!source_stored_rawly || !glGetTextureSubImage) && color::bytes_per_pixel_in_gl_storage(base_format) == color::bytes_per_pixel_in_gl_storage(info.format)) {
                        glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, width, height, 0, surface_upload_format, surface_data_type, nullptr);

                        // Make it a complete texture (what kind of requirement is this)?
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

                        glCopyImageSubData(source_texture, GL_TEXTURE_2D, 0, static_cast<GLint>(start_x), static_cast<GLint>(start_sourced_line), 0, casted_info.texture[0], GL_TEXTURE_2D,
                            0, 0, 0, 0, copy_width, height, 1);
                    } else {
                        // We must do a typeless copy (RPCS3)
                        do_typeless_copy(casted_info.texture[0], source_texture, surface_internal_format, surface_upload_format,
                            surface_data_type, static_cast<int>(bytes_per_pixel_requested), source_format, source_data_type, static_cast<int>(bytes_per_pixel_in_store),
                            static_cast<int>(start_x), static_cast<int>(start_sourced_line), info.width, width, height);

                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    }

                    casted_info.format = base_format;
                    casted_info.cropped_x = start_x;
                    casted_info.cropped_y = start_sourced_line;
                    casted_info.cropped_width = width;
                    casted_info.cropped_height = height;
                    casted_info.last_used_time = current_time;
                    casted_vec.push_back(std::move(casted_info_unq));

                    return prepare_sampling(casted_info.texture[0]);
                } else {
                    if (state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(info.format)) {
                        if (!info.gl_expected_read_texture_view[0]) {
                            if (!info.gl_expected_read_texture_view.init(glGenTextures, glDeleteTextures)) {
                                LOG_ERROR("Unable to initialize texture view for casting texture!");
                                return 0;
                            }
                        }

                        const GLenum raw_format = color::get_raw_store_upload_format_type(info.format);
                        const GLenum raw_type = color::get_raw_store_upload_data_type(info.format);
                        const int bpp = static_cast<int>(color::bytes_per_pixel_in_gl_storage(info.format));
                        if (state.features.support_get_texture_sub_image) {
                            do_typeless_copy(info.gl_expected_read_texture_view[0], info.gl_texture[0], surface_internal_format, surface_upload_format,
                                surface_data_type, bpp, raw_format, raw_type, bpp, 0, 0, info.width, width, height);
                        } else {
                            glBindTexture(GL_TEXTURE_2D, info.gl_expected_read_texture_view[0]);
                            glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, width, height, 0, surface_upload_format, surface_data_type, nullptr);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                            glCopyImageSubData(info.gl_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, info.gl_expected_read_texture_view[0], GL_TEXTURE_2D,
                                0, 0, 0, 0, width, height, 1);
                        }
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

                        return prepare_sampling(info.gl_expected_read_texture_view[0]);
                    }

                    if ((info.is_mipmap_dirty || (info.mipmap_decode != srgb)) && (purpose == SurfaceTextureRetrievePurpose::SAMPLING)) {
                        prepare_sampling(info.gl_texture[0]);
                        info.is_mipmap_dirty = false;
                        info.mipmap_decode = srgb;
                    }

                    return info.gl_texture[0];
                }
            }
        }

        if (!invalidated) {
            if (purpose == SurfaceTextureRetrievePurpose::WRITING) {
                if (used_iterator != last_use_color_surface_index.end()) {
                    last_use_color_surface_index.erase(used_iterator);
                }

                last_use_color_surface_index.push_back(ite->first);
                info.is_ping_pong_dirty = true;
                info.is_mipmap_dirty = true;
                return info.gl_texture[0];
            } else {
                return 0;
            }
        } else if (used_iterator != last_use_color_surface_index.end()) {
            last_use_color_surface_index.erase(used_iterator);
        }
    }

    std::unique_ptr<GLColorSurfaceCacheInfo> info_added = std::make_unique<GLColorSurfaceCacheInfo>();

    info_added->width = width;
    info_added->height = height;
    info_added->original_width = original_width;
    info_added->original_height = original_height;
    info_added->pixel_stride = pixel_stride;
    info_added->data = address;
    info_added->total_bytes = bytes_per_stride * original_height;
    info_added->format = base_format;
    info_added->srgb = write_srgb;
    info_added->swizzle = swizzle;
    info_added->flags = 0;
    info_added->is_ping_pong_dirty = true;
    info_added->is_mipmap_dirty = true;

    if (!info_added->gl_texture.init(glGenTextures, glDeleteTextures)) {
        LOG_ERROR("Failed to initialise color surface texture!");
        color_surface_textures.erase(key);

        return 0;
    }

    GLint texture_handle_return = info_added->gl_texture[0];
    bool store_rawly = false;

    if (state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(base_format)) {
        surface_internal_format = color::get_raw_store_internal_type(base_format);
        surface_upload_format = color::get_raw_store_upload_format_type(base_format);
        surface_data_type = color::get_raw_store_upload_data_type(base_format);

        store_rawly = true;
    }

    allocate_color_storage(*info_added, store_rawly, surface_internal_format, surface_upload_format, surface_data_type, state.res_multiplier);

    // Start from zero as Vulkan does: the content of a new texture is undefined, AMD drivers hand out
    // memory that held other data, which reads as NaN in float formats. Uncharted keeps its exposure in
    // a F11F11F10 surface that it updates from its previous value, so one NaN made the screen black for good.
#ifndef __ANDROID__
    if (glClearTexImage) {
        glClearTexImage(texture_handle_return, 0, surface_upload_format, surface_data_type, nullptr);
    } else
#endif
    {
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(width) * height * 16);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, surface_upload_format, surface_data_type, zeros.data());
    }

    if (const auto previous = color_surface_textures.find(key); previous != color_surface_textures.end()) {
        // the new surface replaces the one at the same address that it does not fit in
        erase_framebuffers_for_color(*previous->second);
        std::erase(last_use_color_surface_index, key);
        release_srgb_copies(*previous->second);
        color_surface_textures.erase(previous);
    }
    color_surface_textures.emplace(key, std::move(info_added));

    // Now that everything goes well, we can start rearranging
    if (last_use_color_surface_index.size() >= MAX_CACHE_SIZE_PER_CONTAINER) {
        // We have to purge a cache along with framebuffer
        // So choose the one that is last used
        const std::uint64_t first_key = last_use_color_surface_index.front();
        // Its texture may be the only copy of its last scene
        const Address evicted_address = static_cast<Address>(first_key);
        store_skipped_surfaces(state, mem, evicted_address, evicted_address + 1);
        const GLColorSurfaceCacheInfo &evicted = *color_surface_textures.find(first_key)->second;
        release_srgb_copies(evicted);
        erase_framebuffers_for_color(evicted);

        last_use_color_surface_index.erase(last_use_color_surface_index.begin());
        state.surface_writes.remove_image(evicted_address);
        color_surface_textures.erase(first_key);
    }

    last_use_color_surface_index.push_back(key);

    return texture_handle_return;
}

void GLSurfaceCache::save_scene_start(GLColorSurfaceCacheInfo &info) {
    GLint width = 0, height = 0, internal_format = 0;
    glBindTexture(GL_TEXTURE_2D, info.gl_texture[0]);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal_format);

    GLint saved_width = 0, saved_height = 0, saved_format = 0;
    if (info.scene_start_texture[0]) {
        glBindTexture(GL_TEXTURE_2D, info.scene_start_texture[0]);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &saved_width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &saved_height);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &saved_format);
    }

    if (saved_width != width || saved_height != height || saved_format != internal_format) {
        info.scene_start_texture.cleanup();
        if (!info.scene_start_texture.init(glGenTextures, glDeleteTextures)) {
            LOG_ERROR("Failed to initialise scene start texture!");
            return;
        }
        glBindTexture(GL_TEXTURE_2D, info.scene_start_texture[0]);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, width, height);
        // integer formats are incomplete with linear filtering
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }

    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    glCopyImageSubData(info.gl_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, info.scene_start_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, width, height, 1);
}

void GLSurfaceCache::begin_scene(Ptr<void> color_address) {
    scene_color_address = color_address.address();
    const auto ite = color_surface_textures.find(scene_color_address);
    // only the surfaces already read while rendered to are saved
    if (ite != color_surface_textures.end() && ite->second->scene_start_texture[0])
        save_scene_start(*ite->second);
}

void GLSurfaceCache::release_srgb_copies(const GLColorSurfaceCacheInfo &info) {
    srgb_copies.erase(info.gl_texture[0]);
    srgb_copies.erase(info.gl_expected_read_texture_view[0]);
    for (const auto &casted : info.casted_textures)
        srgb_copies.erase(casted->texture[0]);
}

GLuint GLSurfaceCache::srgb_view_of(const GLuint texture) const {
    const auto view = srgb_views.find(texture);
    return (view != srgb_views.end()) ? view->second : 0;
}

GLuint GLSurfaceCache::retrieve_srgb_copy(GLuint texture, bool *created) {
    if (const GLuint view = srgb_view_of(texture))
        return view;

    GLint width = 0, height = 0, internal_format = 0;
    glBindTexture(GL_TEXTURE_2D, texture);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal_format);
    // a surface written with gamma is already stored as sRGB
    if (internal_format == GL_SRGB8_ALPHA8)
        return texture;
    if (internal_format != GL_RGBA8) {
        LOG_WARN_ONCE("Trying to use gamma correction with non-compatible surface format {}", log_hex(internal_format));
        return texture;
    }

    // a mutable texture cannot have an sRGB view, sample a copy instead
    std::unique_ptr<SrgbCopy> &copy = srgb_copies[texture];
    if (!copy || copy->width != width || copy->height != height) {
        copy = std::make_unique<SrgbCopy>();
        if (!copy->texture.init(glGenTextures, glDeleteTextures))
            return texture;
        glBindTexture(GL_TEXTURE_2D, copy->texture[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        copy->width = width;
        copy->height = height;
        if (created)
            *created = true;
    }

    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    glCopyImageSubData(texture, GL_TEXTURE_2D, 0, 0, 0, 0, copy->texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, width, height, 1);
    return copy->texture[0];
}

static void respecify_keeping_content(const GLuint texture, const GLenum internal_format, const GLsizei width, const GLsizei height) {
    GLint last_texture = 0, last_pack_buf = 0, last_unpack_buf = 0, last_pack_align = 4, last_unpack_align = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &last_texture);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &last_pack_buf);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &last_unpack_buf);
    glGetIntegerv(GL_PACK_ALIGNMENT, &last_pack_align);

    // OpenGL ES has no glGetTexImage
    if (!glGetTexImage) {
        GLuint temp_texture = 0;
        glGenTextures(1, &temp_texture);
        glBindTexture(GL_TEXTURE_2D, temp_texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, width, height);
        glCopyImageSubData(texture, GL_TEXTURE_2D, 0, 0, 0, 0, temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, width, height, 1);

        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glCopyImageSubData(temp_texture, GL_TEXTURE_2D, 0, 0, 0, 0, texture, GL_TEXTURE_2D, 0, 0, 0, 0, width, height, 1);

        glDeleteTextures(1, &temp_texture);
        glBindTexture(GL_TEXTURE_2D, last_texture);
        return;
    }
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &last_unpack_align);

    GLuint pbo = 0;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(width) * height * 4, nullptr, GL_STREAM_COPY);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    glBindTexture(GL_TEXTURE_2D, texture);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, last_pack_buf);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, last_unpack_buf);
    glPixelStorei(GL_PACK_ALIGNMENT, last_pack_align);
    glPixelStorei(GL_UNPACK_ALIGNMENT, last_unpack_align);
    glDeleteBuffers(1, &pbo);
    glBindTexture(GL_TEXTURE_2D, last_texture);
}

GLuint GLSurfaceCache::find_color_surface(const SurfaceDesc &surface) const {
    const auto ite = color_surface_textures.find(surface.address);
    if (ite == color_surface_textures.end())
        return 0;

    const GLColorSurfaceCacheInfo &info = *ite->second;
    if (info.format != gxm::get_base_format(surface.format) || info.original_width < surface.width || info.original_height < surface.height)
        return 0;
    return info.gl_texture[0];
}

const GLDepthStencilSurfaceCacheInfo *GLSurfaceCache::find_samples(const SurfaceDesc &surface) const {
    for (const size_t index : last_use_depth_stencil_surface_index) {
        const GLDepthStencilSurfaceCacheInfo &info = depth_stencil_textures[index];
        const Ptr<void> data = surface.has_depth() ? info.surface.depth_data : info.surface.stencil_data;
        if (data.address() == surface.address)
            return &info;
    }
    return nullptr;
}

void GLSurfaceCache::set_color_surface_srgb(Ptr<void> address, bool srgb) {
    const auto ite = color_surface_textures.find(address.address());
    if (ite == color_surface_textures.end())
        return;

    GLColorSurfaceCacheInfo &info = *ite->second;
    // same check as for gamma writes: every format stored as RGBA8 can be sRGB
    if (info.srgb == srgb || info.gl_srgb_view[0] || color::translate_internal_format(info.image_format()) != GL_RGBA8)
        return;

    info.srgb = srgb;
    glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    const GLenum internal_format = srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    respecify_keeping_content(info.gl_texture[0], internal_format, info.width, info.height);
    if (info.gl_ping_pong_texture[0])
        respecify_keeping_content(info.gl_ping_pong_texture[0], internal_format, info.width, info.height);
    info.is_mipmap_dirty = true;
    info.is_ping_pong_mipmapped = false;
}

void GLSurfaceCache::flush_srgb_attachment(GLuint texture) {
    if (pending_srgb_flush.empty() || !pending_srgb_flush.erase(texture))
        return;

#ifndef __ANDROID__
    GLint prev_tex = 0, prev_pbo = 0, prev_pack_align = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pbo);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack_align);

    glBindTexture(GL_TEXTURE_2D, texture);
    GLint w = 0, h = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    if (w > 0 && h > 0) {
        const std::size_t need = static_cast<std::size_t>(w) * h * 4;
        if (!srgb_flush_pbo[0] && !srgb_flush_pbo.init(glGenBuffers, glDeleteBuffers)) {
            glBindTexture(GL_TEXTURE_2D, prev_tex);
            return;
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, srgb_flush_pbo[0]);
        if (srgb_flush_pbo_size < need) {
            glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(need), nullptr, GL_STREAM_COPY);
            srgb_flush_pbo_size = need;
        }
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glPixelStorei(GL_PACK_ALIGNMENT, prev_pack_align);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, prev_pbo);
    }
    glBindTexture(GL_TEXTURE_2D, prev_tex);
#endif
}

void GLSurfaceCache::set_gamma_sampling(std::size_t unit, GLuint surface) {
    if (surface)
        gamma_samplings[unit] = { surface, false };
    else
        gamma_samplings.erase(unit);
}

// the sampling state that sync_texture set on the surface, for its sRGB copy
static void copy_sampling_parameters(const GLuint from, const GLuint to) {
    glBindTexture(GL_TEXTURE_2D, from);
    const SamplingParameters values = get_sampling_parameters();
    glBindTexture(GL_TEXTURE_2D, to);
    set_sampling_parameters(values);
}

void GLSurfaceCache::refresh_gamma_samplings() {
    if (gamma_samplings.empty())
        return;

    bool rebound = false;
    for (auto it = gamma_samplings.begin(); it != gamma_samplings.end();) {
        GammaSampling &sampling = it->second;
        const auto surface = std::ranges::find_if(color_surface_textures, [&](const auto &entry) { return entry.second->gl_texture[0] == sampling.surface; });
        if (surface == color_surface_textures.end()) {
            it = gamma_samplings.erase(it);
            continue;
        }

        const bool srgb_storage = surface->second->srgb;
        if (srgb_storage && !sampling.on_copy) {
            ++it;
            continue;
        }

        glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + it->first));
        if (srgb_storage) {
            // RGBA8 storage is decoded through its sRGB view
            const GLuint view = srgb_view_of(sampling.surface);
            glBindTexture(GL_TEXTURE_2D, view ? view : sampling.surface);
        } else {
            // RGBA8 storage is not decoded, sample an sRGB copy of what the surface holds now
            bool created = false;
            const GLuint copy = retrieve_srgb_copy(sampling.surface, &created);
            // a new copy (first use, or remade after a resize) has the default parameters
            if (!sampling.on_copy || created)
                copy_sampling_parameters(sampling.surface, copy);
            glBindTexture(GL_TEXTURE_2D, copy);
            GLint min_filter = 0;
            glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
            if ((min_filter != GL_LINEAR) && (min_filter != GL_NEAREST))
                glGenerateMipmap(GL_TEXTURE_2D);
        }
        sampling.on_copy = !srgb_storage;
        rebound = true;
        ++it;
    }

    // the rest of the renderer binds its textures on unit 0, as sync_texture leaves it
    if (rebound)
        glActiveTexture(GL_TEXTURE0);
}

GLuint GLSurfaceCache::retrieve_ping_pong_color_surface_texture_handle(Ptr<void> address, float mipmap_res_multiplier) {
    auto ite = color_surface_textures.find(address.address());
    if (ite == color_surface_textures.end()) {
        return 0;
    }

    GLColorSurfaceCacheInfo &info = *ite->second;

    if (info.is_ping_pong_dirty) {
        GLenum surface_internal_format = info.srgb ? GL_SRGB8_ALPHA8 : color::translate_internal_format(info.image_format());
        GLenum surface_upload_format = color::translate_format(info.image_format());
        GLenum surface_data_type = color::translate_type(info.image_format());

        if (!info.gl_ping_pong_texture[0]) {
            if (!info.gl_ping_pong_texture.init(glGenTextures, glDeleteTextures)) {
                LOG_ERROR("Failed to initialise ping pong surface texture!");
                return 0;
            }

            glBindTexture(GL_TEXTURE_2D, info.gl_ping_pong_texture[0]);
            glTexImage2D(GL_TEXTURE_2D, 0, surface_internal_format, info.width, info.height, 0, surface_upload_format, surface_data_type, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        } else {
            glBindTexture(GL_TEXTURE_2D, info.gl_ping_pong_texture[0]);
        }

        glCopyImageSubData(info.gl_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, info.gl_ping_pong_texture[0], GL_TEXTURE_2D, 0, 0, 0, 0, info.width, info.height, 1);
        info.is_ping_pong_dirty = false;
        info.is_ping_pong_mipmapped = false;
    }

    if ((mipmap_res_multiplier > 1.0f) && !info.is_ping_pong_mipmapped) {
        generate_surface_mipmaps(info.gl_ping_pong_texture[0], mipmap_res_multiplier);
        info.is_ping_pong_mipmapped = true;
    }

    return info.gl_ping_pong_texture[0];
}

// The Vita keeps one depth sample per MSAA sample: twice as many rows, and twice as many columns with 4x MSAA,
// so games sample the depth of a multisampled render target with these sizes. This renderer does not draw
// multisampled render targets at a higher resolution, so stretch the depth to one texel per sample.
// A texture that starts at another sample than the first one needs a copy too.
GLuint GLSurfaceCache::retrieve_depth_as_texture(const State &state, std::size_t unit, const TextureSource &source, std::int32_t width, std::int32_t height) {
    const auto found = std::ranges::find_if(depth_stencil_textures, [&](const GLDepthStencilSurfaceCacheInfo &info) { return info.surface.depth_data.address() == source.depth; });
    if (found == depth_stencil_textures.end())
        return 0;
    GLDepthStencilSurfaceCacheInfo &info = *found;
    const std::size_t index = std::distance(depth_stencil_textures.begin(), found);
    if (const auto ite = std::ranges::find(last_use_depth_stencil_surface_index, index); ite != last_use_depth_stencil_surface_index.end()) {
        last_use_depth_stencil_surface_index.erase(ite);
        last_use_depth_stencil_surface_index.push_back(index);
    }

    width = std::max(static_cast<std::int32_t>(width * state.res_multiplier), 1);
    height = std::max(static_cast<std::int32_t>(height * state.res_multiplier), 1);
    const SceGxmMultisampleMode multisample_mode = state.surface_writes.get_multisample_mode(source.depth, SamplesKind::Depth);
    const std::int32_t scale_x = (multisample_mode == SCE_GXM_MULTISAMPLE_4X) ? 2 : 1;
    const std::int32_t scale_y = (multisample_mode != SCE_GXM_MULTISAMPLE_NONE) ? 2 : 1;
    // The size of the image is rounded down, so its last samples can be past its end
    const std::int32_t column = std::min(static_cast<std::int32_t>(source.column * state.res_multiplier), info.width * scale_x - 1);
    const std::int32_t row = std::min(static_cast<std::int32_t>(source.row * state.res_multiplier), info.height * scale_y - 1);
    if (multisample_mode == SCE_GXM_MULTISAMPLE_NONE && info.width == width && info.height == height && column == 0 && row == 0)
        return info.gl_texture[0];

    // The textures of a draw can read different parts, so each unit has its own copy
    DepthCopy &copy = depth_copies[unit];
    if (!copy.texture[0] && !copy.texture.init(glGenTextures, glDeleteTextures)) {
        LOG_ERROR("Failed to initialise depth copy texture!");
        return 0;
    }
    if (copy.internal_format != info.internal_format || copy.width != width || copy.height != height) {
        glBindTexture(GL_TEXTURE_2D, copy.texture[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, info.internal_format, width, height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
        copy.internal_format = info.internal_format;
        copy.width = width;
        copy.height = height;
    }

    if (!depth_scale_framebuffers[0] && !depth_scale_framebuffers.init(glGenFramebuffers, glDeleteFramebuffers)) {
        LOG_ERROR("Failed to initialise depth scale framebuffers!");
        return 0;
    }

    GLint last_read_framebuffer = 0, last_draw_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &last_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &last_draw_framebuffer);
    const GLboolean scissor_enabled = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean depth_mask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, depth_scale_framebuffers[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, info.gl_texture[0], 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, depth_scale_framebuffers[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, copy.texture[0], 0);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);

    const std::int32_t image_right = info.width * scale_x - column;
    const std::int32_t image_bottom = info.height * scale_y - row;
    if (width > image_right || height > image_bottom) {
        const GLfloat far_depth = 1.0f;
        glClearBufferfv(GL_DEPTH, 0, &far_depth);
    }
    glBlitFramebuffer(0, 0, info.width, info.height, -column, -row, image_right, image_bottom, GL_DEPTH_BUFFER_BIT, GL_NEAREST);

    glDepthMask(depth_mask);
    if (scissor_enabled)
        glEnable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, last_read_framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, last_draw_framebuffer);

    return copy.texture[0];
}

// Preserve loaded depth/stencil while changing the size or format of the storage.
// The transfer type on desktop contains one float depth and one stencil word per
// pixel. ES resizes same-format storage.
static bool respecify_depth_stencil_texture(GLenum internal_format, GLsizei old_width, GLsizei old_height, GLsizei width, GLsizei height) {
#ifdef __ANDROID__
    // Android has a single depth/stencil format. A same-format framebuffer blit
    // preserves both aspects without desktop-only readback.
    GLObjectArray<1> temporary;
    GLObjectArray<2> framebuffers;
    if (!temporary.init(glGenTextures, glDeleteTextures) || !framebuffers.init(glGenFramebuffers, glDeleteFramebuffers))
        return false;

    GLint texture, read_framebuffer, draw_framebuffer, unpack_buffer;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);
    const GLboolean scissor_enabled = glIsEnabled(GL_SCISSOR_TEST);
    const auto restore_state = [&]() {
        glBindTexture(GL_TEXTURE_2D, texture);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack_buffer);
        if (scissor_enabled)
            glEnable(GL_SCISSOR_TEST);
    };

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, temporary[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, old_width, old_height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, texture, 0);
    glReadBuffer(GL_NONE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffers[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, temporary[0], 0);
    const GLenum no_color = GL_NONE;
    glDrawBuffers(1, &no_color);
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE
        || glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        restore_state();
        return false;
    }

    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, old_width, old_height, 0, 0, old_width, old_height,
        GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, temporary[0], 0);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, texture, 0);
    glBlitFramebuffer(0, 0, std::min(old_width, width), std::min(old_height, height),
        0, 0, std::min(old_width, width), std::min(old_height, height),
        GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    restore_state();
    return true;
#else
    GLObjectArray<1> transfer;
    if (!transfer.init(glGenBuffers, glDeleteBuffers))
        return false;

    constexpr std::array<GLenum, 10> pixel_store = {
        GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_PACK_SKIP_ROWS, GL_PACK_SWAP_BYTES,
        GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SWAP_BYTES
    };
    std::array<GLint, pixel_store.size()> previous;
    for (size_t i = 0; i < pixel_store.size(); i++) {
        glGetIntegerv(pixel_store[i], &previous[i]);
        glPixelStorei(pixel_store[i], i % 5 == 0 ? 8 : 0);
    }
    GLint pack_buffer, unpack_buffer;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, transfer[0]);
    glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(old_width) * old_height * 8, nullptr, GL_STREAM_COPY);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, transfer[0]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, old_width);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, std::min(old_width, width), std::min(old_height, height),
        GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack_buffer);
    for (size_t i = 0; i < pixel_store.size(); i++)
        glPixelStorei(pixel_store[i], previous[i]);
    return true;
#endif
}

void GLSurfaceCache::set_stencil_address(State &state, MemState &mem, GLDepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data) {
    if (info.surface.stencil_data == stencil_data)
        return;

    // This texture may have the only copy of the stencil at the old address, and another one of that at the new address
    release_samples(state, mem, info.surface.stencil_data.address(), SamplesKind::Stencil);
    release_samples(state, mem, stencil_data.address(), SamplesKind::Stencil);
    for (GLDepthStencilSurfaceCacheInfo &other : depth_stencil_textures) {
        if (other.surface.stencil_data == stencil_data)
            other.surface.stencil_data.reset();
    }
    info.surface.stencil_data = stencil_data;
}

GLuint GLSurfaceCache::retrieve_depth_stencil_texture_handle(State &state, MemState &mem, const SceGxmDepthStencilSurface &surface, std::int32_t force_width, std::int32_t force_height) {
    if (!target) {
        LOG_ERROR("Unable to retrieve Depth Stencil texture with no active render target!");
        return 0;
    }

    const GLenum internal_format = support_unclamped_depth && gxm::is_float_depth_format(surface.get_format())
        ? UNCLAMPED_DEPTH_STENCIL_FORMAT
        : GL_DEPTH32F_STENCIL8;
    force_width = static_cast<int32_t>(force_width * state.res_multiplier);
    force_height = static_cast<int32_t>(force_height * state.res_multiplier);

    const bool is_stencil_only = surface.depth_data.address() == 0;
    std::size_t found_index = static_cast<std::size_t>(-1);

    // The whole depth stencil struct is reserved for future use
    for (std::size_t i = 0; i < depth_stencil_textures.size(); i++) {
        if ((!is_stencil_only && depth_stencil_textures[i].surface.depth_data == surface.depth_data)
            || (is_stencil_only && depth_stencil_textures[i].surface.stencil_data == surface.stencil_data)) {
            found_index = i;
            break;
        }
    }

    if (found_index != static_cast<std::size_t>(-1)) {
        auto ite = std::ranges::find(last_use_depth_stencil_surface_index, found_index);
        if (ite != last_use_depth_stencil_surface_index.end()) {
            last_use_depth_stencil_surface_index.erase(ite);
            last_use_depth_stencil_surface_index.push_back(found_index);
        }

        GLDepthStencilSurfaceCacheInfo &cached_info = depth_stencil_textures[found_index];
        if (!is_stencil_only) {
            // The same depth can come with stencil at another address
            set_stencil_address(state, mem, cached_info, surface.stencil_data);
        } else if (surface.force_load && !(state.surface_writes.can_load_stencil() && state.surface_writes.has_samples_in_memory(cached_info.surface.depth_data.address(), SamplesKind::Depth))) {
            store_skipped_samples(state, mem, cached_info.surface.depth_data.address());
        } else { // The scene can replace the depth of the texture too
            release_samples(state, mem, cached_info.surface.depth_data.address(), SamplesKind::Depth);
        }

        // A stencil-only binding can keep either packed format. Reallocating it
        // would discard stencil loaded from an earlier depth/stencil binding.
        const GLenum new_format = is_stencil_only ? cached_info.internal_format : internal_format;
        const GLsizei width = std::max(cached_info.width, force_width);
        const GLsizei height = std::max(cached_info.height, force_height);
        if (new_format != cached_info.internal_format || width != cached_info.width || height != cached_info.height) {
            glBindTexture(GL_TEXTURE_2D, cached_info.gl_texture[0]);
            if (surface.force_load) {
                if (!respecify_depth_stencil_texture(new_format, cached_info.width, cached_info.height, width, height))
                    return 0;
            } else {
                release_samples(state, mem, cached_info.surface.depth_data.address(), SamplesKind::Depth);
                release_samples(state, mem, cached_info.surface.stencil_data.address(), SamplesKind::Stencil);
                glBindTexture(GL_TEXTURE_2D, cached_info.gl_texture[0]);
                glTexImage2D(GL_TEXTURE_2D, 0, new_format, width, height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
            }
            cached_info.internal_format = new_format;
            cached_info.width = width;
            cached_info.height = height;
        }

        return depth_stencil_textures[found_index].gl_texture[0];
    }

    // Now that everything goes well, we can start rearranging
    // Almost carbon copy but still too specific
    if (last_use_depth_stencil_surface_index.size() >= MAX_CACHE_SIZE_PER_CONTAINER) {
        // We have to purge a cache along with framebuffer
        // So choose the one that is last used
        const std::size_t index = last_use_depth_stencil_surface_index.front();
        // Its texture may be the only copy of its last scene
        release_samples(state, mem, depth_stencil_textures[index].surface.depth_data.address(), SamplesKind::Depth);
        release_samples(state, mem, depth_stencil_textures[index].surface.stencil_data.address(), SamplesKind::Stencil);
        GLuint ds_texture_handle = depth_stencil_textures[index].gl_texture[0];

        for (auto it = framebuffer_array.cbegin(); it != framebuffer_array.cend();) {
            if (((it->first >> 32) & 0xFFFFFFFF) == ds_texture_handle) {
                it = framebuffer_array.erase(it);
            } else {
                ++it;
            }
        }

        last_use_depth_stencil_surface_index.erase(last_use_depth_stencil_surface_index.begin());
        depth_stencil_textures[index].flags = GLSurfaceCacheInfo::FLAG_FREE;

        found_index = index;
    }

    if (found_index == static_cast<std::size_t>(-1)) {
        // Still nowhere to found a free slot? We can search maybe
        for (std::size_t i = 0; i < depth_stencil_textures.size(); i++) {
            if (depth_stencil_textures[i].flags & GLSurfaceCacheInfo::FLAG_FREE) {
                if (depth_stencil_textures[i].gl_texture[0] == 0) {
                    if (!depth_stencil_textures[i].gl_texture.init(glGenTextures, glDeleteTextures)) {
                        LOG_ERROR("Fail to initialize depth stencil texture!");
                        return 0;
                    }
                }
                found_index = i;
                break;
            }
        }
    }

    if (found_index == static_cast<std::size_t>(-1)) {
        LOG_ERROR("No free depth stencil texture cache slot!");
        return 0;
    }

    last_use_depth_stencil_surface_index.push_back(found_index);
    depth_stencil_textures[found_index].flags = 0;
    depth_stencil_textures[found_index].surface = surface;
    depth_stencil_textures[found_index].surface.stencil_data.reset();
    set_stencil_address(state, mem, depth_stencil_textures[found_index], surface.stencil_data);
    depth_stencil_textures[found_index].width = force_width;
    depth_stencil_textures[found_index].height = force_height;

    glBindTexture(GL_TEXTURE_2D, depth_stencil_textures[found_index].gl_texture[0]);
    depth_stencil_textures[found_index].internal_format = internal_format;
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, force_width, force_height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);

    return depth_stencil_textures[found_index].gl_texture[0];
}

GLuint GLSurfaceCache::retrieve_framebuffer_handle(State &state, MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
    GLuint *color_texture_handle, GLuint *ds_texture_handle) {
    if (!target) {
        LOG_ERROR("Unable to retrieve framebuffer with no active render target!");
        return 0;
    }

    if (!color && !depth_stencil) {
        LOG_ERROR("Depth stencil and color surface are both null!");
        return 0;
    }

    GLuint color_handle = 0;
    GLuint ds_handle = 0;

    if (color) {
        std::uint32_t swizzle_set = color->colorFormat & SCE_GXM_COLOR_SWIZZLE_MASK;
        color_handle = retrieve_color_surface_texture_handle(state, mem, color->width,
            color->height, color->strideInPixels, gxm::get_base_format(color->colorFormat), color->data,
            SurfaceTextureRetrievePurpose::WRITING, swizzle_set, color->gamma != 0);
        SurfaceDesc image = describe_color_surface(*color);
        if (const auto ite = color_surface_textures.find(color->data.address()); ite != color_surface_textures.end()) {
            GLColorSurfaceCacheInfo &info = *ite->second;
            const bool linear = color->surfaceType == SCE_GXM_COLOR_SURFACE_LINEAR;
            // A smaller scene leaves the rest of the image as it is
            if (info.pixel_stride == image.stride && info.linear == linear)
                image = image.widened(mem, info.original_width, info.original_height);
            info.linear = linear;
        }
        if (GLState::can_store_surfaces
            && state.surface_writes.begin_scene(state, mem, image, uncleared_color_textures.contains(color_handle))
            && static_cast<GLState &>(state).load_color_surface(mem, color_handle, image)) {
            uncleared_color_textures.erase(color_handle);
            state.surface_writes.mark_loaded(image.address);
        }
    } else {
        color_handle = target->attachments[0];
    }

    if (depth_stencil) {
        // A scene without downscale draws every sample
        const int32_t sample_scale = color && !color->downscale && target->multisample_mode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1;
        ds_handle = retrieve_depth_stencil_texture_handle(state, mem, *depth_stencil, target->guest_width * sample_scale, target->guest_height * sample_scale);
    } else {
        ds_handle = target->attachments[1];
    }

    // gamma corrected draws are encoded by the hardware into the sRGB view, the rest writes the storage as it is
    GLuint attach_handle = color_handle;
    if (color && color->gamma) {
        if (const GLuint view = srgb_view_of(color_handle))
            attach_handle = view;
    }

    const std::uint64_t key = (attach_handle | (static_cast<std::uint64_t>(ds_handle) << 32));
    auto ite = framebuffer_array.find(key);

    if (ite != framebuffer_array.end()) {
        if (color_texture_handle) {
            *color_texture_handle = color_handle;
        }

        if (ds_texture_handle) {
            *ds_texture_handle = ds_handle;
        }

        return ite->second[0];
    }

    // the storage and the sRGB view share their content, only the first framebuffer of the pair starts cleared
    const GLuint sibling_handle = (attach_handle != color_handle) ? color_handle : srgb_view_of(color_handle);
    const bool sibling_exists = sibling_handle && framebuffer_array.contains(sibling_handle | (static_cast<std::uint64_t>(ds_handle) << 32));

    // Create a new framebuffer for our sake
    GLObjectArray<1> &fb = framebuffer_array[key];
    if (!fb.init(glGenFramebuffers, glDeleteFramebuffers)) {
        LOG_ERROR("Can't initialize framebuffer!");
        return 0;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);

    if (color && state.features.preserve_f16_nan_as_u16 && renderer::gl::color::is_write_surface_stored_rawly(gxm::get_base_format(color->colorFormat))) {
        glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, color_handle, 0);

        const GLenum buffers[] = { GL_NONE, GL_COLOR_ATTACHMENT1 };
        glDrawBuffers(2, buffers);
    } else {
        glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, attach_handle, 0);
    }

    glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, ds_handle, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        LOG_ERROR("Framebuffer is not completed. Proceed anyway...");

    // the content a surface kept when it grew must not be cleared
    const bool clear_color = color ? (uncleared_color_textures.erase(color_handle) > 0) : !sibling_exists;
    // sync_depth_stencil_data() clears the depth of a surface, unless the scene loads it
    const bool clear_depth = !sibling_exists && !depth_stencil;
    if (clear_color || clear_depth) {
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClearDepthf(1.0f);
        glClear((clear_color ? GL_COLOR_BUFFER_BIT : 0) | (clear_depth ? GL_DEPTH_BUFFER_BIT : 0));
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (color_texture_handle) {
        *color_texture_handle = color_handle;
    }

    if (ds_texture_handle) {
        *ds_texture_handle = ds_handle;
    }

    return fb[0];
}

bool GLSurfaceCache::can_view_as_srgb(const GLenum internal_format) const {
    return support_srgb_decode && glTextureView && ((internal_format == GL_RGBA8) || (internal_format == GL_SRGB8_ALPHA8));
}

void GLSurfaceCache::allocate_color_storage(GLColorSurfaceCacheInfo &info, const bool store_rawly, const GLenum internal_format, const GLenum upload_format, const GLenum data_type, const float res_multiplier) {
    const GLuint texture = info.gl_texture[0];
    glBindTexture(GL_TEXTURE_2D, texture);
    uncleared_color_textures.insert(texture);

    // raw surfaces keep the F16 bit patterns in an integer texture, blending goes through a float view of it
    if (store_rawly && glTextureView) {
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, info.width, info.height);
        if (info.gl_float_view.init(glGenTextures, glDeleteTextures)) {
            glTextureView(info.gl_float_view[0], GL_TEXTURE_2D, texture, GL_RGBA16F, 0, 1, 0, 1);
            raw_to_float_view[texture] = info.gl_float_view[0];
        }
    } else if (can_view_as_srgb(internal_format)) {
        // Gamma corrected draws and reads go through an sRGB view instead of respecifying the storage,
        // which AMD keeps sampling with the previous format
        const GLsizei max_levels = static_cast<GLsizei>(std::log2(std::max(info.width, info.height))) + 1;
        const GLsizei mip_levels = (res_multiplier > 1.0f) ? static_cast<GLsizei>(std::ceil(std::log2(res_multiplier))) + 1 : 1;
        const GLsizei levels = std::min(mip_levels, max_levels);
        glTexStorage2D(GL_TEXTURE_2D, levels, GL_RGBA8, info.width, info.height);
        if (info.gl_srgb_view.init(glGenTextures, glDeleteTextures)) {
            glTextureView(info.gl_srgb_view[0], GL_TEXTURE_2D, texture, GL_SRGB8_ALPHA8, 0, levels, 0, 1);
            srgb_views[texture] = info.gl_srgb_view[0];
            glBindTexture(GL_TEXTURE_2D, info.gl_srgb_view[0]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, texture);
        }
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, internal_format, info.width, info.height, 0, upload_format, data_type, nullptr);
    }

    const GLint filter = store_rawly ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
}

void GLSurfaceCache::erase_framebuffers_for_color(const GLColorSurfaceCacheInfo &info) {
    const GLuint tex = info.gl_texture[0];
    const GLuint fv = info.gl_float_view[0];
    const GLuint sv = info.gl_srgb_view[0];
    std::erase_if(framebuffer_array, [&](const auto &fb) {
        const GLuint c = static_cast<GLuint>(fb.first & 0xFFFFFFFF);
        return c == tex || (fv != 0 && c == fv) || (sv != 0 && c == sv);
    });
    if (fv != 0)
        raw_to_float_view.erase(tex);
    if (sv != 0)
        srgb_views.erase(tex);
}

GLuint GLSurfaceCache::retrieve_float_blend_framebuffer_handle(GLuint color_handle, GLuint ds_handle) {
    const auto view_it = raw_to_float_view.find(color_handle);
    if (view_it == raw_to_float_view.end())
        return 0;

    const GLuint float_handle = view_it->second;
    const std::uint64_t key = (float_handle | (static_cast<std::uint64_t>(ds_handle) << 32));
    if (const auto ite = framebuffer_array.find(key); ite != framebuffer_array.end())
        return ite->second[0];

    GLObjectArray<1> &fb = framebuffer_array[key];
    if (!fb.init(glGenFramebuffers, glDeleteFramebuffers))
        return 0;

    glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, float_handle, 0);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, ds_handle, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        LOG_ERROR("Float blend framebuffer is not completed. Proceed anyway...");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return fb[0];
}

GLuint GLSurfaceCache::sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t width, uint32_t height, const std::uint32_t pitch, float *uvs, const float res_multiplier, SceFVector2 &texture_size, SceGxmColorFormat &color_format) {
    auto ite = color_surface_textures.lower_bound(address.address());
    if (ite == color_surface_textures.end()) {
        return 0;
    }

    width = static_cast<uint32_t>(width * res_multiplier);
    height = static_cast<uint32_t>(height * res_multiplier);

    const GLColorSurfaceCacheInfo &info = *ite->second;

    if (info.pixel_stride == pitch) {
        // In assumption the format is RGBA8
        const std::size_t data_delta = address.address() - ite->first;
        std::uint32_t limited_height = height;
        if ((data_delta % (pitch * 4)) == 0) {
            std::uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / (pitch * 4)) * res_multiplier);
            if ((start_sourced_line + height) > info.height) {
                // Sometimes the surface is just missing a little bit of lines
                if (start_sourced_line < info.height) {
                    // Just limit the height and display it
                    limited_height = info.height - start_sourced_line;
                } else {
                    LOG_ERROR("Trying to present non-existen segment in cached color surface!");
                    return 0;
                }
            }

            // Calculate uvs
            // First two top left, the two others bottom right
            uvs[0] = 0.0f;
            uvs[1] = static_cast<float>(start_sourced_line) / info.height;
            uvs[2] = static_cast<float>(width) / info.width;
            uvs[3] = static_cast<float>(start_sourced_line + limited_height) / info.height;

            texture_size.x = info.width;
            texture_size.y = info.height;
            color_format = static_cast<SceGxmColorFormat>(info.format | info.swizzle);

            return info.gl_texture[0];
        }
    }

    return 0;
}

std::vector<uint32_t> GLSurfaceCache::dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch, float res_multiplier, bool support_get_texture_sub_image) {
    auto ite = color_surface_textures.lower_bound(address.address());
    if (ite == color_surface_textures.end() || ite->second->pixel_stride != pitch) {
        return {};
    }

    const GLColorSurfaceCacheInfo &info = *ite->second;

    const uint32_t data_delta = address.address() - ite->first;
    const uint32_t pitch_byte = pitch * 4;
    if (info.pixel_stride != pitch || data_delta % pitch_byte != 0)
        return {};

    const uint32_t line_delta = static_cast<uint32_t>((data_delta / pitch_byte) * res_multiplier);
    if (line_delta >= info.height)
        return {};

    if (!support_get_texture_sub_image && (line_delta != 0 || info.width != width || info.height != height)) {
        LOG_ERROR("Dumping this frame is not supported on the OpenGL renderer");
        return {};
    }

    const uint32_t real_height = std::min(height, info.height - line_delta);

    std::vector<uint32_t> frame(width * height, 0);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);

    // retrieve the texture, it is on the GPU right now
    if (support_get_texture_sub_image) {
        glGetTextureSubImage(info.gl_texture[0], 0, 0, line_delta, 0, width, real_height, 1, GL_RGBA, GL_UNSIGNED_BYTE, frame.size() * 4, frame.data());
    } else {
        GLint last_texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &last_texture);

        glBindTexture(GL_TEXTURE_2D, info.gl_texture[0]);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, frame.data());

        glBindTexture(GL_TEXTURE_2D, last_texture);
    }

    return frame;
}

Address GLSurfaceCache::transfer_fill(const State &state, const SceGxmTransferImage &dest, std::uint32_t fill_color) {
    if (dest.width == 0 || dest.height == 0)
        return 0;

    auto ite = color_surface_textures.lower_bound(dest.address.address());
    if (ite == color_surface_textures.end())
        return 0;

    GLColorSurfaceCacheInfo &info = *ite->second;
    // the texture of a tiled surface is linear, the fill offsets are not
    if (!info.linear)
        return 0;
    const std::uint32_t fill_bpp = (gxm::get_bits_per_pixel(dest.format) + 7) >> 3;
    const std::uint32_t surface_bpp = color::bytes_per_pixel(info.format);
    if (fill_bpp == 0 || surface_bpp == 0)
        return 0;

    const std::int64_t byte_offset = static_cast<std::int64_t>(dest.address.address() - ite->first)
        + static_cast<std::int64_t>(dest.y) * dest.stride
        + static_cast<std::int64_t>(dest.x) * fill_bpp;
    if (byte_offset < 0 || static_cast<std::size_t>(byte_offset) >= info.total_bytes)
        return 0;

    const std::int64_t surface_row_bytes = static_cast<std::int64_t>(info.pixel_stride) * surface_bpp;
    if (surface_row_bytes <= 0 || dest.stride != surface_row_bytes)
        return 0;
    // a fill covering part of a pixel would have to keep the rest of its bytes
    if ((byte_offset % surface_bpp) != 0 || ((static_cast<std::uint64_t>(dest.width) * fill_bpp) % surface_bpp) != 0)
        return 0;

    const std::int32_t start_y = static_cast<std::int32_t>(byte_offset / surface_row_bytes);
    const std::int32_t start_x = static_cast<std::int32_t>((byte_offset % surface_row_bytes) / surface_bpp);
    const std::int32_t width_px = static_cast<std::int32_t>(static_cast<std::uint64_t>(dest.width) * fill_bpp / surface_bpp);
    const std::int32_t height_px = static_cast<std::int32_t>(dest.height);
    // a fill running into the next line would only be applied in part
    if (static_cast<std::int64_t>(start_x) + width_px > static_cast<std::int64_t>(info.pixel_stride))
        return 0;

    // the upscaled pixels whose centers fall in the filled pixels, as rasterization and readback pick them
    // the allocated size is truncated, so its ratio to the native size can differ from the multiplier
    const float scale_x = info.original_width ? static_cast<float>(info.width) / info.original_width : state.res_multiplier;
    const float scale_y = info.original_height ? static_cast<float>(info.height) / info.original_height : state.res_multiplier;
    const auto scale = [](std::int32_t v, float ratio) { return static_cast<GLint>(std::ceil(v * ratio - 0.5f)); };
    const GLint x = std::clamp<GLint>(scale(start_x, scale_x), 0, info.width);
    const GLint y = std::clamp<GLint>(scale(start_y, scale_y), 0, info.height);
    const GLsizei w = std::clamp<GLsizei>(scale(start_x + width_px, scale_x) - x, 0, info.width - x);
    const GLsizei h = std::clamp<GLsizei>(scale(start_y + height_px, scale_y) - y, 0, info.height - y);
    if (w <= 0 || h <= 0)
        return 0;

    const bool store_rawly = state.features.preserve_f16_nan_as_u16 && color::is_write_surface_stored_rawly(info.format);
    const GLenum upload_format = store_rawly ? color::get_raw_store_upload_format_type(info.format) : color::translate_format(info.image_format());
    const GLenum data_type = store_rawly ? color::get_raw_store_upload_data_type(info.format) : color::translate_type(info.image_format());

    // the interlocked draws write the surface as an image
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);

    if (fill_color == 0) {
#ifdef __ANDROID__
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(w) * h * 16);
        GLint last_texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &last_texture);
        glBindTexture(GL_TEXTURE_2D, info.gl_texture[0]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, upload_format, data_type, zeros.data());
        glBindTexture(GL_TEXTURE_2D, last_texture);
#else
        glClearTexSubImage(info.gl_texture[0], 0, x, y, 0, w, h, 1, upload_format, data_type, nullptr);
#endif
    } else {
#ifdef __ANDROID__
        return 0;
#else
        // the fill value is in the guest layout, which the upload format must share
        if (fill_bpp != surface_bpp || fill_bpp > 4 || info.swizzle != 0 || color::bytes_per_pixel_in_gl_storage(info.format) != surface_bpp)
            return 0;
        glClearTexSubImage(info.gl_texture[0], 0, x, y, 0, w, h, 1, upload_format, data_type, &fill_color);
#endif
    }

    info.is_ping_pong_dirty = true;
    info.is_mipmap_dirty = true;
    return static_cast<Address>(ite->first);
}

} // namespace renderer::gl

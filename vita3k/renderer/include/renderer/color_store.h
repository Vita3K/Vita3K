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
#include <mem/util.h>
#include <renderer/gxm_types.h>
#include <renderer/surface_layout.h>

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

struct MemState;

namespace renderer {

constexpr uint32_t MAX_ROW_PIXELS = 4096;

// A color surface, or the depth or stencil samples of a depth stencil surface, in guest memory
struct SurfaceDesc {
    Address address;
    uint32_t width;
    uint32_t height;
    // In pixels
    uint32_t stride;
    layout::Type layout;
    SceGxmColorFormat format;
    // What the samples of a depth stencil surface are: D16, S8D24, DF32, DF32M or S8. Then format only has the right size.
    // Without a value for a color surface.
    std::optional<SceGxmDepthStencilFormat> samples{};
    // The mask that the last scene left in DF32M samples
    bool mask = false;
    // The first columns and rows, which are all that a scene can draw to, 0 for all. Only for a swizzled surface, since its
    // pixels are at other places with another size.
    uint32_t drawn_width = 0;
    uint32_t drawn_height = 0;

    bool has_depth() const {
        return samples && samples != SCE_GXM_DEPTH_STENCIL_FORMAT_S8;
    }
    bool has_stencil() const {
        return samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 || samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24;
    }

    SceGxmColorBaseFormat base_format() const;
    // In guest memory
    uint32_t bytes_per_pixel() const;
    // The first address after the surface
    Address end() const;
    // Whether its pixels take all the memory of the pixels of other
    bool covers(const SurfaceDesc &other) const;
    // Whether a pixel of it and one of other are in the same memory. Can be true for two surfaces with different layouts or
    // strides that only have memory between the same addresses.
    bool overlaps(const SurfaceDesc &other) const;
    // Whether every pixel of texture is at the place of one of its pixels, or of a component of it
    bool contains(const SurfaceDesc &texture) const;
    // How many of the first columns and rows have their pixels at the same places in both, 0 for none
    std::pair<uint32_t, uint32_t> get_common_size(const SurfaceDesc &other) const;
    // The column and row of the first pixel of texture, the column counted in pixels of texture. No value if an image of the
    // surface has the other ones at other places. The texture can still have more rows and columns than the surface.
    std::optional<std::pair<uint32_t, uint32_t>> find_start(const SurfaceDesc &texture) const;
    // Whether every pixel of other has the same place in both
    bool has_places_of(const SurfaceDesc &other) const;
    // The same with the components of its pixels at the same places too
    bool has_pixels_of(const SurfaceDesc &other) const;
    // The surface with the size of an image that has more of its rows and columns. It stays as it is if this size would
    // move its pixels, or if its memory was allocated again with fewer rows.
    SurfaceDesc widened(const MemState &mem, uint32_t image_width, uint32_t image_height) const;

    bool operator==(const SurfaceDesc &) const = default;
};

SurfaceDesc describe_color_surface(const SceGxmColorSurface &surface);

std::optional<std::vector<uint8_t>> read_surface_memory(MemState &mem, const SurfaceDesc &surface);
// The memory of the depth and stencil samples, none for the ones the surface doesn't have
std::optional<SurfaceDesc> describe_depth(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height);
std::optional<SurfaceDesc> describe_stencil(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height);
// Both of a surface, which are in one host image. No value for one that has no memory of its own.
using DepthStencilDesc = std::array<std::optional<SurfaceDesc>, 2>;
// The memory of the first level of a texture. The format only has the right size.
SurfaceDesc describe_texture(const SceGxmTexture &texture);

// The pixels a backend reads back from its image of a surface, one component after the other in R, G, B, A order
enum class HostPixels {
    // The components of the guest format, with the same sizes. The packed ones have these layouts, from the top bit:
    // R4G4B4A4, R5G6B5, A1R5G5B5, A2B10G10R10 and B10G11R11.
    Guest,
    // 8 bits a component, for U8U8U8, U4U4U4U4, U5U6U5, U1U5U5U5, U8U3U3U2, and 8 bit formats with alpha but not all colors
    Rgba8,
    // 16 bits for red and for green, for the formats with only green
    Rg16,
    // Half floats, for U2F10F10F10 and SE5M9M9M9
    Rgba16f,
};

// The format to use for the host image of a surface. The pixels of a scene have all four components until they are
// stored, so a format that doesn't store the first ones has an image with more components than it stores. Blending and
// the color mask then treat alpha as alpha.
SceGxmColorBaseFormat get_image_format(SceGxmColorFormat format);

// The order after the alpha of the lowest bits has moved to the highest ones. Another order stays as it is.
SceGxmColorSwizzle4Mode with_high_alpha(SceGxmColorSwizzle4Mode order);
// Whether a texture has its smallest component, alpha or a blue of 10 bits, at the other end of the pixel than the image
// of a surface has it, so that its components have bits of two components of the image
bool has_components_at_other_bits(SceGxmColorFormat surface, SceGxmTextureFormat sampled);

// The bytes of a pixel the backend reads back
uint32_t host_bytes_per_pixel(SceGxmColorBaseFormat format, HostPixels pixels);

// Whether store_color_surface() and load_color_surface() can convert between surfaces of this format and these pixels
bool can_store_color_surface(SceGxmColorFormat format, HostPixels pixels);

// Whether the pixels are the same on the host and in guest memory, with the components in the same order
bool holds_guest_bits(SceGxmColorFormat format, HostPixels pixels);

// Whether a linear copy of the pixels, with the stride of the surface, is what the guest expects
bool is_stored_as_is(const SurfaceDesc &surface, HostPixels pixels);

// Writes the pixels of rect to guest, the memory of the surface. Pixel (x, y) is at y * row_bytes + x * the bytes of a
// host pixel in linear. Only the memory of the pixels of rect is written.
void store_color_surface(const SurfaceDesc &surface, uint8_t *guest, HostPixels pixels, const uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect);

// The other way around, from the memory of the surface to the pixels of rect in linear. Storing them again keeps their colors.
void load_color_surface(const SurfaceDesc &surface, const uint8_t *guest, HostPixels pixels, uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect);

// A backend reads back the depth of all the samples as floats and then their stencil as bytes, whatever of them the surface has.
// A row of stencil values takes a multiple of 4 bytes.
uint32_t host_stencil_offset(const SurfaceDesc &surface);
uint32_t host_stencil_row_bytes(const SurfaceDesc &surface);
uint32_t host_samples_size(const SurfaceDesc &surface);

// Writes the depth and stencil samples to guest, the memory of the surface
void store_depth_stencil(const SurfaceDesc &surface, uint8_t *guest, const uint8_t *host);

// The other way around. Storing the samples again gives the same memory, but for the mask of DF32M.
void load_depth_stencil(const SurfaceDesc &surface, const uint8_t *guest, uint8_t *host);

} // namespace renderer

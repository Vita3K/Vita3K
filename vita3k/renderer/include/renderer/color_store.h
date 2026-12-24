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

#include <cstdint>
#include <optional>

struct MemState;

namespace renderer {

// A color surface in guest memory
struct ColorSurfaceDesc {
    Address address;
    uint32_t width;
    uint32_t height;
    // In pixels
    uint32_t stride;
    layout::Type layout;
    SceGxmColorFormat format;
    // The first columns and rows, which are all that a scene can draw to, 0 for all. Only for a swizzled surface, since its
    // pixels are at other places with another size.
    uint32_t drawn_width = 0;
    uint32_t drawn_height = 0;

    // The first address after the surface
    Address end() const;
    // Whether its pixels take all the memory of the pixels of other
    bool covers(const ColorSurfaceDesc &other) const;
    // Whether a pixel of it and one of other are in the same memory. Can be true for two surfaces with different layouts or
    // strides that only have memory between the same addresses.
    bool overlaps(const ColorSurfaceDesc &other) const;
    // Whether every pixel of texture is at the place of one of its pixels, or of a component of it
    bool contains(const ColorSurfaceDesc &texture) const;
    // Whether an image of it has every pixel of other, at the same place and with the same components
    bool has_pixels_of(const ColorSurfaceDesc &other) const;
    // The surface with the size of an image that has more of its rows and columns. Another size would move swizzled
    // pixels, so a swizzled surface stays as it is. So does one whose memory was allocated again with fewer rows.
    ColorSurfaceDesc widened(const MemState &mem, uint32_t image_width, uint32_t image_height) const;

    bool operator==(const ColorSurfaceDesc &) const = default;
};

ColorSurfaceDesc describe_color_surface(const SceGxmColorSurface &surface);
// The memory of the depth and stencil samples, none for the ones the surface doesn't have. The format only has the right size.
std::optional<ColorSurfaceDesc> describe_depth(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height);
std::optional<ColorSurfaceDesc> describe_stencil(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height);
// The memory of the first level of a texture. The format only has the right size.
ColorSurfaceDesc describe_texture(const SceGxmTexture &texture);
// The memory of a linear transfer image, none if its rows go backwards or don't start at whole pixels. The format only has
// the right size.
std::optional<ColorSurfaceDesc> describe_transfer(const SceGxmTransferImage &image);

// The pixels a backend reads back from its image of a surface, one component after the other in R, G, B, A order
enum class HostPixels {
    // The components of the guest format, with the same sizes. The packed ones have these layouts, from the top bit:
    // R4G4B4A4, R5G6B5, A1R5G5B5, A2R10G10B10, B10G11R11 and E5B9G9R9.
    Guest,
    // 8 bits a component, for U8U8U8, U4U4U4U4, U5U6U5, U1U5U5U5 and U8U3U3U2
    Rgba8,
    // Half floats, for U2F10F10F10 and SE5M9M9M9
    Rgba16f,
};

// The bytes of a pixel the backend reads back
uint32_t host_bytes_per_pixel(SceGxmColorBaseFormat format, HostPixels pixels);

// Whether store_color_surface() and load_color_surface() can convert between surfaces of this format and these pixels
bool can_store_color_surface(SceGxmColorFormat format, HostPixels pixels);

// Whether the pixels are the same on the host and in guest memory, with the components in the same order
bool holds_guest_bits(SceGxmColorFormat format, HostPixels pixels);

// Whether a linear copy of the pixels, with the stride of the surface, is what the guest expects
bool is_stored_as_is(const ColorSurfaceDesc &surface, HostPixels pixels);

// Writes the pixels of rect to guest, the memory of the surface. Pixel (x, y) is at y * row_bytes + x * the bytes of a
// host pixel in linear. Only the memory of the pixels of rect is written.
void store_color_surface(const ColorSurfaceDesc &surface, uint8_t *guest, HostPixels pixels, const uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect);

// The other way around, from the memory of the surface to the pixels of rect in linear. Storing them again keeps their colors.
void load_color_surface(const ColorSurfaceDesc &surface, const uint8_t *guest, HostPixels pixels, uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect);

} // namespace renderer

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

#include <renderer/color_store.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <renderer/functions.h>
#include <util/align.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace renderer {

// The widest surface is 4096 pixels
static constexpr uint32_t MAX_ROW_PIXELS = 4096;
static constexpr uint32_t MAX_PIXEL_BYTES = 8;

namespace {

// The memory of a surface as rows of bytes with the same distance, rows of tiles for a tiled one
struct Rows {
    uint32_t distance;
    uint32_t used;
    uint32_t count;
};

Rows get_rows(const SurfaceDesc &surface) {
    const uint32_t bytes_per_pixel = surface.bytes_per_pixel();
    if (surface.layout == layout::Type::Linear && surface.width <= surface.stride)
        return { surface.stride * bytes_per_pixel, surface.width * bytes_per_pixel, surface.height };
    if (surface.layout == layout::Type::Tiled && align(surface.width, layout::TILE_SIZE) <= surface.stride) {
        const uint32_t tile_bytes = layout::TILE_SIZE * layout::TILE_SIZE * bytes_per_pixel;
        return { surface.stride / layout::TILE_SIZE * tile_bytes, align(surface.width, layout::TILE_SIZE) / layout::TILE_SIZE * tile_bytes,
            align(surface.height, layout::TILE_SIZE) / layout::TILE_SIZE };
    }
    const uint32_t size = surface.end() - surface.address;
    return { size, size, 1 };
}

// The width and height of the parts whose pixels are next to each other in memory: a pixel of a linear surface, a tile, or a
// square of a swizzled surface
uint32_t get_block_size(const SurfaceDesc &surface) {
    if (surface.layout == layout::Type::Swizzled)
        return std::min(surface.width, surface.height);
    return surface.layout == layout::Type::Tiled ? layout::TILE_SIZE : 1;
}

// The first address after the pixels that a scene can draw to
Address drawn_end(const SurfaceDesc &surface) {
    if (!surface.drawn_width)
        return surface.end();
    // A swizzled pixel is after all the ones above and to the left of it
    const uint32_t last = layout::swizzled_index(surface.drawn_width - 1, surface.drawn_height - 1, surface.width, surface.height);
    return surface.address + (last + 1) * surface.bytes_per_pixel();
}

// A format with pixels of this many bytes
SceGxmColorFormat format_of_size(uint32_t bytes_per_pixel) {
    switch (bytes_per_pixel) {
    case 1: return SCE_GXM_COLOR_FORMAT_U8_R;
    case 2: return SCE_GXM_COLOR_FORMAT_U16_R;
    case 3: return SCE_GXM_COLOR_FORMAT_U8U8U8_BGR;
    case 8: return SCE_GXM_COLOR_FORMAT_F32F32_GR;
    default: return SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    }
}

// Whether the rows of a linear surface have all the bytes of the rows of another one
bool has_bytes_of(const SurfaceDesc &surface, const SurfaceDesc &other) {
    const Rows rows = get_rows(surface);
    const Rows other_rows = get_rows(other);
    // The rows of the other one can go into the next ones
    if (surface.layout != layout::Type::Linear || other.layout != layout::Type::Linear || other.address < surface.address
        || other_rows.distance != rows.distance || other.width > other.stride)
        return false;
    const uint32_t row = (other.address - surface.address) / rows.distance;
    const uint32_t start = (other.address - surface.address) % rows.distance;
    return row + other_rows.count <= rows.count && start + other_rows.used <= rows.used;
}

} // namespace

SceGxmColorBaseFormat SurfaceDesc::base_format() const {
    return gxm::get_base_format(format);
}

uint32_t SurfaceDesc::bytes_per_pixel() const {
    return gxm::bits_per_pixel(base_format()) / 8;
}

Address SurfaceDesc::end() const {
    uint32_t pixels = stride * height;
    if (layout == layout::Type::Swizzled)
        pixels = width * height;
    else if (layout == layout::Type::Tiled)
        // The last tile of a row can be past a stride that isn't a multiple of the tile size
        pixels = layout::tiled_index(std::max(align(width, layout::TILE_SIZE), align_down(stride, layout::TILE_SIZE)), align_down(height - 1, layout::TILE_SIZE), stride);
    return address + pixels * bytes_per_pixel();
}

bool SurfaceDesc::covers(const SurfaceDesc &other) const {
    if (*this == other || contains(other) || has_bytes_of(*this, other))
        return true;
    if (drawn_width || other.address < address || other.end() > end())
        return false;
    // Every byte of its memory belongs to a pixel
    if (layout == layout::Type::Linear && width == stride)
        return true;
    if (layout == layout::Type::Tiled && width == stride && width % layout::TILE_SIZE == 0 && height % layout::TILE_SIZE == 0)
        return true;
    return layout == layout::Type::Swizzled && std::has_single_bit(width) && std::has_single_bit(height);
}

bool SurfaceDesc::overlaps(const SurfaceDesc &other) const {
    if (other.address >= drawn_end(*this) || address >= drawn_end(other))
        return false;
    const SurfaceDesc &first = address <= other.address ? *this : other;
    const SurfaceDesc &second = address <= other.address ? other : *this;
    const Rows rows = get_rows(first);
    const Rows other_rows = get_rows(second);
    if (layout != other.layout || rows.distance != other_rows.distance)
        return true;

    // The second one starts in this row of the first one, and its rows can end in the next one
    const uint32_t row = (second.address - first.address) / rows.distance;
    const uint32_t start = (second.address - first.address) % rows.distance;
    return (start < rows.used && row < rows.count) || (start + other_rows.used > rows.distance && row + 1 < rows.count);
}

bool SurfaceDesc::contains(const SurfaceDesc &texture) const {
    if (texture.address < address || texture.layout != layout || drawn_width)
        return false;
    if (layout == layout::Type::Swizzled)
        return has_places_of(texture);
    // The place of a pixel in a tile depends on its size
    if (layout == layout::Type::Tiled && texture.bytes_per_pixel() != bytes_per_pixel())
        return false;
    const Rows rows = get_rows(*this);
    const Rows texture_rows = get_rows(texture);
    if (texture_rows.distance != rows.distance)
        return false;

    const uint32_t row = (texture.address - address) / rows.distance;
    const uint32_t start = (texture.address - address) % rows.distance;
    if (layout == layout::Type::Linear) {
        // Its pixels can start between the ones that an image of the surface can be read as
        return start % texture.bytes_per_pixel() == 0 && has_bytes_of(*this, texture);
    }
    // Only the first pixels of the last tiles can be in the surface
    const uint32_t tile_bytes = layout::TILE_SIZE * layout::TILE_SIZE * bytes_per_pixel();
    return texture.stride == stride && start % tile_bytes == 0 && start / tile_bytes * layout::TILE_SIZE + texture.width <= width
        && row * layout::TILE_SIZE + texture.height <= height;
}

std::pair<uint32_t, uint32_t> SurfaceDesc::get_common_size(const SurfaceDesc &other) const {
    const bool has_same_rows = layout == layout::Type::Swizzled || stride == other.stride;
    if (address != other.address || layout != other.layout || !has_same_rows || bytes_per_pixel() != other.bytes_per_pixel())
        return {};
    const uint32_t block_size = get_block_size(*this);
    const uint32_t other_block_size = get_block_size(other);
    if (block_size == other_block_size)
        return { std::min(width, other.width), std::min(height, other.height) };
    // A swizzled surface is a row or a column of squares. The first one starts with all the smaller squares, and has the second
    // one of a column below them too.
    const uint32_t size = std::min(block_size, other_block_size);
    const uint32_t smaller_height = block_size < other_block_size ? height : other.height;
    return { size, std::min(smaller_height, size * 2) };
}

std::optional<std::pair<uint32_t, uint32_t>> SurfaceDesc::find_start(const SurfaceDesc &texture) const {
    // The rows of a smaller swizzled texture have another size
    if (has_places_of(texture))
        return std::pair{ 0u, 0u };
    const uint32_t pixel_bytes = texture.bytes_per_pixel();
    const uint32_t offset = texture.address - address;
    if (texture.address < address || texture.layout != layout || texture.stride * pixel_bytes != stride * bytes_per_pixel() || offset % pixel_bytes != 0)
        return std::nullopt;
    const uint32_t pixel = offset / pixel_bytes;
    const uint32_t block_size = get_block_size(texture);
    // The place of a pixel in a block depends on the size of a pixel
    if (get_block_size(*this) != block_size || pixel % (block_size * block_size) != 0 || (layout != layout::Type::Linear && pixel_bytes != bytes_per_pixel()))
        return std::nullopt;
    const uint32_t block = pixel / (block_size * block_size);
    const uint32_t blocks_per_row = texture.stride / block_size;
    const uint32_t column = block % blocks_per_row * block_size;
    // The rest of longer rows would be in the next rows of the surface. Only the unused last half in the rows of a texture of the
    // right halves of larger pixels can be there.
    const uint32_t column_in_pixel = column % std::max(bytes_per_pixel() / pixel_bytes, 1u);
    if (column - column_in_pixel + texture.width > texture.stride)
        return std::nullopt;
    return std::pair{ column, block / blocks_per_row * block_size };
}

bool SurfaceDesc::has_places_of(const SurfaceDesc &other) const {
    return get_common_size(other) == std::pair{ other.width, other.height };
}

bool SurfaceDesc::has_pixels_of(const SurfaceDesc &other) const {
    return format == other.format && has_places_of(other);
}

SurfaceDesc SurfaceDesc::widened(const MemState &mem, uint32_t image_width, uint32_t image_height) const {
    SurfaceDesc image = *this;
    image.width = image_width;
    image.height = image_height;
    if (layout == layout::Type::Swizzled)
        image.stride = image_width;
    return image.has_places_of(*this) && is_valid_addr_len(mem, address, image.end() - address) ? image : *this;
}

SurfaceDesc describe_color_surface(const SceGxmColorSurface &surface) {
    SurfaceDesc desc{
        .address = surface.data.address(),
        .width = surface.width,
        .height = surface.height,
        .stride = surface.strideInPixels,
        .layout = layout::Type::Linear,
        .format = surface.colorFormat,
    };
    if (surface.surfaceType == SCE_GXM_COLOR_SURFACE_TILED) {
        desc.layout = layout::Type::Tiled;
    } else if (surface.surfaceType == SCE_GXM_COLOR_SURFACE_SWIZZLED) {
        desc.layout = layout::Type::Swizzled;
        // No pixel is at another place with another stride
        desc.stride = desc.width;
    }
    return desc;
}

static uint32_t bytes_per_sample(SceGxmDepthStencilFormat samples) {
    switch (samples) {
    case SCE_GXM_DEPTH_STENCIL_FORMAT_S8: return 1;
    case SCE_GXM_DEPTH_STENCIL_FORMAT_D16: return 2;
    default: return 4;
    }
}

static SurfaceDesc describe_samples(const SceGxmDepthStencilSurface &surface, Address address, uint32_t width, uint32_t height, SceGxmDepthStencilFormat samples) {
    return {
        .address = address,
        .width = std::min(width, surface.get_stride()),
        .height = height,
        .stride = surface.get_stride(),
        .layout = surface.get_type() == SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR ? layout::Type::Linear : layout::Type::Tiled,
        .format = format_of_size(bytes_per_sample(samples)),
        .samples = samples,
        .mask = samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M && surface.mask,
    };
}

std::optional<SurfaceDesc> describe_depth(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height) {
    if (!surface.depth_data)
        return std::nullopt;
    // The stencil of these two is in memory of its own
    SceGxmDepthStencilFormat samples = surface.get_format();
    if (samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32_S8)
        samples = SCE_GXM_DEPTH_STENCIL_FORMAT_DF32;
    else if (samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8)
        samples = SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M;
    return describe_samples(surface, surface.depth_data.address(), width, height, samples);
}

std::optional<SurfaceDesc> describe_stencil(const SceGxmDepthStencilSurface &surface, uint32_t width, uint32_t height) {
    if (!surface.stencil_data)
        return std::nullopt;
    return describe_samples(surface, surface.stencil_data.address(), width, height, SCE_GXM_DEPTH_STENCIL_FORMAT_S8);
}

SurfaceDesc describe_texture(const SceGxmTexture &texture) {
    // No surface has the pixels of a format with less than a byte for each
    const uint32_t bytes_per_pixel = std::max(gxm::bits_per_pixel(gxm::get_base_format(gxm::get_format(texture))) / 8, 1u);
    SurfaceDesc desc{
        .address = static_cast<Address>(texture.data_addr << 2),
        .width = gxm::get_width(texture),
        .height = gxm::get_height(texture),
        .layout = layout::Type::Swizzled,
        .format = format_of_size(bytes_per_pixel),
    };
    if (texture.texture_type() == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY) {
        // Its pixels are at the same place as in a texture with these sizes
        desc.width = next_power_of_two(desc.width);
        desc.height = next_power_of_two(desc.height);
    }
    desc.stride = desc.width;
    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        desc.layout = layout::Type::Linear;
        desc.stride = gxm::get_stride_in_bytes(texture) / bytes_per_pixel;
        break;
    case SCE_GXM_TEXTURE_LINEAR:
        desc.layout = layout::Type::Linear;
        desc.stride = align(desc.width, 8);
        break;
    case SCE_GXM_TEXTURE_TILED:
        desc.layout = layout::Type::Tiled;
        desc.stride = align(desc.width, layout::TILE_SIZE);
        break;
    default:
        break;
    }
    return desc;
}

SceGxmColorBaseFormat get_image_format(SceGxmColorFormat format) {
    switch (format) {
    case SCE_GXM_COLOR_FORMAT_U8_A:
    case SCE_GXM_COLOR_FORMAT_U8U8_RA:
    case SCE_GXM_COLOR_FORMAT_U8U8_AR:
        return SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8;
    case SCE_GXM_COLOR_FORMAT_S8_A:
    case SCE_GXM_COLOR_FORMAT_S8S8_RA:
    case SCE_GXM_COLOR_FORMAT_S8S8_AR:
        return SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8;
    case SCE_GXM_COLOR_FORMAT_U16_G:
        return SCE_GXM_COLOR_BASE_FORMAT_U16U16;
    case SCE_GXM_COLOR_FORMAT_S16_G:
        return SCE_GXM_COLOR_BASE_FORMAT_S16S16;
    case SCE_GXM_COLOR_FORMAT_F16_G:
        return SCE_GXM_COLOR_BASE_FORMAT_F16F16;
    default:
        return gxm::get_base_format(format);
    }
}

SceGxmColorSwizzle4Mode with_high_alpha(SceGxmColorSwizzle4Mode order) {
    switch (order) {
    case SCE_GXM_COLOR_SWIZZLE4_RGBA:
        return SCE_GXM_COLOR_SWIZZLE4_ARGB;
    case SCE_GXM_COLOR_SWIZZLE4_BGRA:
        return SCE_GXM_COLOR_SWIZZLE4_ABGR;
    default:
        return order;
    }
}

bool has_components_at_other_bits(SceGxmColorFormat surface, SceGxmTextureFormat sampled) {
    const uint32_t surface_order = surface & SCE_GXM_COLOR_SWIZZLE_MASK;
    // Whether the smallest component is in the lowest bits
    bool surface_low, sampled_low;
    SceGxmColorBaseFormat base_format;
    switch (gxm::get_base_format(sampled)) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10: {
        const auto order = static_cast<SceGxmColorSwizzle4Mode>(surface_order);
        surface_low = with_high_alpha(order) != order;
        sampled_low = texture::has_low_alpha(sampled);
        break;
    }
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
        surface_low = surface_order == SCE_GXM_COLOR_SWIZZLE3_RGB;
        sampled_low = (sampled & SCE_GXM_TEXTURE_SWIZZLE_MASK) == SCE_GXM_TEXTURE_SWIZZLE3_RGB;
        break;
    default:
        return false;
    }
    // The bits of other component sizes are read with the smallest one in the highest bits
    if (!texture::convert_base_texture_format_to_base_color_format(gxm::get_base_format(sampled), base_format) || base_format != gxm::get_base_format(surface))
        return sampled_low;
    return surface_low != sampled_low;
}

uint32_t host_bytes_per_pixel(SceGxmColorBaseFormat format, HostPixels pixels) {
    switch (pixels) {
    case HostPixels::Rgba8:
    case HostPixels::Rg16:
        return 4;
    case HostPixels::Rgba16f:
        return 8;
    case HostPixels::Guest:
        break;
    }
    return gxm::bits_per_pixel(format) / 8;
}

// How many components of how many bytes a format has, 0 components for a packed format
struct Components {
    uint32_t count;
    uint32_t bytes;
};

static Components get_components(SceGxmColorBaseFormat format) {
    switch (format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8:
        return { 1, 1 };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8:
        return { 2, 1 };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
        return { 3, 1 };
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8:
        return { 4, 1 };
    case SCE_GXM_COLOR_BASE_FORMAT_U16:
    case SCE_GXM_COLOR_BASE_FORMAT_S16:
    case SCE_GXM_COLOR_BASE_FORMAT_F16:
        return { 1, 2 };
    case SCE_GXM_COLOR_BASE_FORMAT_U16U16:
    case SCE_GXM_COLOR_BASE_FORMAT_S16S16:
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16:
        return { 2, 2 };
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
        return { 4, 2 };
    case SCE_GXM_COLOR_BASE_FORMAT_F32:
        return { 1, 4 };
    case SCE_GXM_COLOR_BASE_FORMAT_F32F32:
        return { 2, 4 };
    default:
        return { 0, 0 };
    }
}

// The host component each guest component comes from, the first one in memory first
using ComponentOrder = std::array<uint8_t, 4>;

static ComponentOrder get_component_order(SceGxmColorFormat format, uint32_t count) {
    const uint32_t swizzle = format & SCE_GXM_COLOR_SWIZZLE_MASK;
    switch (format) {
    case SCE_GXM_COLOR_FORMAT_U8_A:
    case SCE_GXM_COLOR_FORMAT_S8_A:
        return { 3 };
    case SCE_GXM_COLOR_FORMAT_U8U8_RA:
    case SCE_GXM_COLOR_FORMAT_S8S8_RA:
        return { 3, 0 };
    case SCE_GXM_COLOR_FORMAT_U8U8_AR:
    case SCE_GXM_COLOR_FORMAT_S8S8_AR:
        return { 0, 3 };
    case SCE_GXM_COLOR_FORMAT_U16_G:
    case SCE_GXM_COLOR_FORMAT_S16_G:
    case SCE_GXM_COLOR_FORMAT_F16_G:
        return { 1 };
    default:
        break;
    }
    switch (count) {
    case 2:
        if (swizzle == SCE_GXM_COLOR_SWIZZLE2_RG)
            return { 1, 0 };
        break;
    case 3:
        if (swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB)
            return { 2, 1, 0 };
        break;
    case 4:
        if (swizzle == SCE_GXM_COLOR_SWIZZLE4_ARGB)
            return { 2, 1, 0, 3 };
        if (swizzle == SCE_GXM_COLOR_SWIZZLE4_RGBA)
            return { 3, 2, 1, 0 };
        if (swizzle == SCE_GXM_COLOR_SWIZZLE4_BGRA)
            return { 3, 0, 1, 2 };
        break;
    default:
        break;
    }
    return { 0, 1, 2, 3 };
}

// Where the fields of a packed guest pixel start
struct FieldShifts {
    uint32_t r, g, b, a;

    uint32_t pack(uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha) const {
        return (red << r) | (green << g) | (blue << b) | (alpha << a);
    }

    // The fields in R, G, B, A order
    std::array<uint32_t, 4> unpack(uint32_t pixel, uint32_t color_bits, uint32_t alpha_bits) const {
        const uint32_t color_mask = (1 << color_bits) - 1;
        return { (pixel >> r) & color_mask, (pixel >> g) & color_mask, (pixel >> b) & color_mask, (pixel >> a) & ((1 << alpha_bits) - 1) };
    }
};

// The order the format names the fields in, with color_bits bits for R, G and B and alpha_bits for A
static FieldShifts get_field_shifts(uint32_t swizzle, uint32_t color_bits, uint32_t alpha_bits) {
    switch (swizzle) {
    case SCE_GXM_COLOR_SWIZZLE4_ARGB:
        return { 2 * color_bits, color_bits, 0, 3 * color_bits };
    case SCE_GXM_COLOR_SWIZZLE4_RGBA:
        return { 2 * color_bits + alpha_bits, color_bits + alpha_bits, alpha_bits, 0 };
    case SCE_GXM_COLOR_SWIZZLE4_BGRA:
        return { alpha_bits, color_bits + alpha_bits, 2 * color_bits + alpha_bits, 0 };
    default:
        return { 0, color_bits, 2 * color_bits, 3 * color_bits };
    }
}

// These have no branches and use signed numbers, so that the compiler can convert many pixels at once

// Cuts a half to 5 bits of exponent and 5 of mantissa. Negative numbers become 0 and a NaN stays one.
static int32_t half_to_f10(int32_t half) {
    const int32_t cut = (half >> 5) | (half > 0x7C00 ? 1 : 0);
    return half > 0x7FFF ? 0 : cut;
}

// The top two bits of a half from 0 to 1, a NaN becomes 0
static int32_t half_to_u2(int32_t half) {
    const int32_t steps = (half >= 0x3400 ? 1 : 0) + (half >= 0x3800 ? 1 : 0) + (half >= 0x3A00 ? 1 : 0);
    return half > 0x7C00 ? 0 : steps;
}

// Cuts three halves to 9 bit mantissas with the exponent of the largest one. NaNs become 0. Negative numbers do too,
// but their exponent counts.
static uint32_t pack_shared_exponent(uint16_t low, uint16_t middle, uint16_t high) {
    std::array<uint32_t, 3> halves{ low, middle, high };
    uint32_t largest_exponent = 0;
    for (uint32_t &half : halves) {
        if ((half & 0x7FFF) > 0x7C00)
            half = 0;
        largest_exponent = std::max(largest_exponent, (half >> 10) & 0x1F);
    }

    // A mantissa m stands for m / 512 * 2^(exponent - 15)
    uint32_t packed = (largest_exponent == 0 ? 0 : std::min(largest_exponent + 1, 31u)) << 27;
    for (uint32_t i = 0; i < 3; i++) {
        if (halves[i] & 0x8000)
            continue;
        const uint32_t exponent = halves[i] >> 10;
        // The mantissa gets a leading 1 even if the number is 0 or too small to have one. So 0 is not stored as 0 when
        // the other two are small as well.
        const uint32_t mantissa = (0x400 | (halves[i] & 0x3FF)) >> std::min(largest_exponent + 2 - exponent, 31u);
        // Infinity becomes the largest number
        packed |= (exponent == 31 ? 0x1FF : mantissa) << (9 * i);
    }
    return packed;
}

// The opposite of pack_shared_exponent() for one of the mantissas
static uint16_t shared_exponent_to_half(uint32_t mantissa, uint32_t exponent) {
    if (mantissa == 0)
        return 0;
    // The number is mantissa * 2^(exponent - 24) and the smallest half is 2^-24
    const uint32_t top_bit = std::bit_width(mantissa) - 1;
    if (exponent + top_bit < 10)
        return static_cast<uint16_t>(mantissa << exponent);
    return static_cast<uint16_t>(((exponent + top_bit - 9) << 10) | ((mantissa << (10 - top_bit)) & 0x3FF));
}

// Converts each pixel with convert, a function from a Src to a Dst
template <typename Dst, typename Src, typename Convert>
static void convert_row(uint8_t *dst, const uint8_t *src, uint32_t width, Convert convert) {
    for (uint32_t x = 0; x < width; x++) {
        Src from;
        std::memcpy(&from, src + x * sizeof(from), sizeof(from));
        const Dst to = static_cast<Dst>(convert(from));
        std::memcpy(dst + x * sizeof(to), &to, sizeof(to));
    }
}

// Moves the components of a pixel, Pixel is an integer of its size and T one of the size of a component
template <typename Pixel, typename T>
static void order_components(uint8_t *dst, const uint8_t *src, uint32_t width, const ComponentOrder &order) {
    constexpr uint32_t count = sizeof(Pixel) / sizeof(T);
    constexpr uint32_t bits = sizeof(T) * 8;
    std::array<uint32_t, count> shifts;
    for (uint32_t i = 0; i < count; i++)
        shifts[i] = order[i] * bits;

    convert_row<Pixel, Pixel>(dst, src, width, [shifts](Pixel from) {
        Pixel to = 0;
        for (uint32_t i = 0; i < count; i++)
            to |= static_cast<Pixel>(static_cast<T>(from >> shifts[i])) << (i * bits);
        return to;
    });
}

// For the formats that have the same components on the host
static void order_row(uint8_t *dst, const uint8_t *src, uint32_t width, const Components &components, const ComponentOrder &order) {
    if (components.bytes == 1) {
        if (components.count == 2)
            order_components<uint16_t, uint8_t>(dst, src, width, order);
        else
            order_components<uint32_t, uint8_t>(dst, src, width, order);
    } else if (components.bytes == 2) {
        if (components.count == 2)
            order_components<uint32_t, uint16_t>(dst, src, width, order);
        else
            order_components<uint64_t, uint16_t>(dst, src, width, order);
    } else {
        order_components<uint64_t, uint32_t>(dst, src, width, order);
    }
}

// For the formats that store count of the four components of a host pixel
static void order_rgba8_row(uint8_t *dst, const uint8_t *src, uint32_t width, uint32_t count, const ComponentOrder &order) {
    for (uint32_t x = 0; x < width; x++) {
        for (uint32_t i = 0; i < count; i++)
            dst[x * count + i] = src[x * 4 + order[i]];
    }
}

static void load_rgba8_row(uint8_t *dst, const uint8_t *src, uint32_t width, uint32_t count, const ComponentOrder &order) {
    for (uint32_t x = 0; x < width; x++) {
        const std::array<uint8_t, 4> missing{ 0, 0, 0, 0xFF };
        std::ranges::copy(missing, dst + x * 4);
        for (uint32_t i = 0; i < count; i++)
            dst[x * 4 + order[i]] = src[x * count + i];
    }
}

static void pack_row(uint8_t *dst, const uint8_t *src, uint32_t width, SceGxmColorBaseFormat format, uint32_t swizzle, HostPixels pixels) {
    using Rgba8 = std::array<uint8_t, 4>;
    using Rgba16f = std::array<uint16_t, 4>;

    switch (format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4: {
        const FieldShifts shifts = get_field_shifts(swizzle, 4, 4);
        if (pixels == HostPixels::Rgba8) {
            convert_row<uint16_t, Rgba8>(dst, src, width, [shifts](const Rgba8 &c) {
                return shifts.pack(c[0] >> 4, c[1] >> 4, c[2] >> 4, c[3] >> 4);
            });
        } else {
            convert_row<uint16_t, uint16_t>(dst, src, width, [shifts](uint16_t c) {
                return shifts.pack(c >> 12, (c >> 8) & 0xF, (c >> 4) & 0xF, c & 0xF);
            });
        }
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        if (pixels == HostPixels::Rgba8) {
            const bool rgb = swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB;
            convert_row<uint16_t, Rgba8>(dst, src, width, [rgb](const Rgba8 &c) {
                return ((c[rgb ? 0 : 2] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[rgb ? 2 : 0] >> 3);
            });
        } else {
            // Only BGR gets here, RGB is stored as it is
            convert_row<uint16_t, uint16_t>(dst, src, width, [](uint16_t c) {
                return ((c & 0x1F) << 11) | (c & 0x7E0) | (c >> 11);
            });
        }
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5: {
        const FieldShifts shifts = get_field_shifts(swizzle, 5, 1);
        if (pixels == HostPixels::Rgba8) {
            convert_row<uint16_t, Rgba8>(dst, src, width, [shifts](const Rgba8 &c) {
                return shifts.pack(c[0] >> 3, c[1] >> 3, c[2] >> 3, c[3] >> 7);
            });
        } else {
            convert_row<uint16_t, uint16_t>(dst, src, width, [shifts](uint16_t c) {
                return shifts.pack((c >> 10) & 0x1F, (c >> 5) & 0x1F, c & 0x1F, c >> 15);
            });
        }
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
        // ARGB is its only order
        convert_row<uint16_t, Rgba8>(dst, src, width, [](const Rgba8 &c) {
            return (c[3] << 8) | (c[0] & 0xE0) | ((c[1] >> 5) << 2) | (c[2] >> 6);
        });
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10: {
        const FieldShifts shifts = get_field_shifts(swizzle, 10, 2);
        convert_row<uint32_t, uint32_t>(dst, src, width, [shifts](uint32_t c) {
            return shifts.pack(c & 0x3FF, (c >> 10) & 0x3FF, (c >> 20) & 0x3FF, c >> 30);
        });
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10: {
        const FieldShifts shifts = get_field_shifts(swizzle, 10, 2);
        // Two halves at once, R and B in the low bits, which vectorizes better than four of 16 bits
        convert_row<uint32_t, std::array<uint32_t, 2>>(dst, src, width, [shifts](const std::array<uint32_t, 2> &c) {
            return shifts.pack(half_to_f10(c[0] & 0xFFFF), half_to_f10(c[0] >> 16), half_to_f10(c[1] & 0xFFFF), half_to_u2(c[1] >> 16));
        });
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        // Only RGB gets here, BGR is stored as it is
        convert_row<uint32_t, uint32_t>(dst, src, width, [](uint32_t c) {
            return ((c & 0x7FF) << 21) | (((c >> 11) & 0x7FF) << 10) | (c >> 22);
        });
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9: {
        const bool rgb = swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB;
        convert_row<uint32_t, Rgba16f>(dst, src, width, [rgb](const Rgba16f &c) {
            return rgb ? pack_shared_exponent(c[2], c[1], c[0]) : pack_shared_exponent(c[0], c[1], c[2]);
        });
        break;
    }
    default:
        break;
    }
}

// The opposite of pack_row()
static void unpack_row(uint8_t *dst, const uint8_t *src, uint32_t width, SceGxmColorBaseFormat format, uint32_t swizzle, HostPixels pixels) {
    using Rgba8 = std::array<uint8_t, 4>;
    using Rgba16f = std::array<uint16_t, 4>;

    // Repeats the top bits in the low ones, so that the largest value becomes 255
    const auto widen = [](uint32_t value, uint32_t bits) {
        value <<= 8 - bits;
        for (; bits < 8; bits *= 2)
            value |= value >> bits;
        return static_cast<uint8_t>(value);
    };

    switch (format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4: {
        const FieldShifts shifts = get_field_shifts(swizzle, 4, 4);
        if (pixels == HostPixels::Rgba8) {
            convert_row<Rgba8, uint16_t>(dst, src, width, [shifts, widen](uint16_t pixel) {
                const auto [r, g, b, a] = shifts.unpack(pixel, 4, 4);
                return Rgba8{ widen(r, 4), widen(g, 4), widen(b, 4), widen(a, 4) };
            });
        } else {
            convert_row<uint16_t, uint16_t>(dst, src, width, [shifts](uint16_t pixel) {
                const auto [r, g, b, a] = shifts.unpack(pixel, 4, 4);
                return (r << 12) | (g << 8) | (b << 4) | a;
            });
        }
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        if (pixels == HostPixels::Rgba8) {
            const bool rgb = swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB;
            convert_row<Rgba8, uint16_t>(dst, src, width, [rgb, widen](uint16_t pixel) {
                const uint8_t high = widen(pixel >> 11, 5);
                const uint8_t low = widen(pixel & 0x1F, 5);
                return Rgba8{ rgb ? high : low, widen((pixel >> 5) & 0x3F, 6), rgb ? low : high, 0xFF };
            });
        } else {
            // Swapping red and blue twice gives the same pixel
            pack_row(dst, src, width, format, swizzle, pixels);
        }
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5: {
        const FieldShifts shifts = get_field_shifts(swizzle, 5, 1);
        if (pixels == HostPixels::Rgba8) {
            convert_row<Rgba8, uint16_t>(dst, src, width, [shifts, widen](uint16_t pixel) {
                const auto [r, g, b, a] = shifts.unpack(pixel, 5, 1);
                return Rgba8{ widen(r, 5), widen(g, 5), widen(b, 5), widen(a, 1) };
            });
        } else {
            convert_row<uint16_t, uint16_t>(dst, src, width, [shifts](uint16_t pixel) {
                const auto [r, g, b, a] = shifts.unpack(pixel, 5, 1);
                return (a << 15) | (r << 10) | (g << 5) | b;
            });
        }
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
        convert_row<Rgba8, uint16_t>(dst, src, width, [widen](uint16_t pixel) {
            return Rgba8{ widen((pixel >> 5) & 7, 3), widen((pixel >> 2) & 7, 3), widen(pixel & 3, 2), static_cast<uint8_t>(pixel >> 8) };
        });
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10: {
        const FieldShifts shifts = get_field_shifts(swizzle, 10, 2);
        convert_row<uint32_t, uint32_t>(dst, src, width, [shifts](uint32_t pixel) {
            const auto [r, g, b, a] = shifts.unpack(pixel, 10, 2);
            return (a << 30) | (b << 20) | (g << 10) | r;
        });
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10: {
        const FieldShifts shifts = get_field_shifts(swizzle, 10, 2);
        convert_row<Rgba16f, uint32_t>(dst, src, width, [shifts](uint32_t pixel) {
            // 0, 1/3, 2/3 and 1
            constexpr std::array<uint16_t, 4> alphas{ 0, 0x3555, 0x3955, 0x3C00 };
            const auto [r, g, b, a] = shifts.unpack(pixel, 10, 2);
            return Rgba16f{ static_cast<uint16_t>(r << 5), static_cast<uint16_t>(g << 5), static_cast<uint16_t>(b << 5), alphas[a] };
        });
        break;
    }
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        // Only RGB gets here, BGR is loaded as it is
        texture::convert_f11f11f10_to_f10f11f11(dst, src, width, 1);
        break;
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9: {
        const bool rgb = swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB;
        convert_row<Rgba16f, uint32_t>(dst, src, width, [rgb](uint32_t pixel) {
            const uint32_t exponent = pixel >> 27;
            const uint16_t low = shared_exponent_to_half(pixel & 0x1FF, exponent);
            const uint16_t middle = shared_exponent_to_half((pixel >> 9) & 0x1FF, exponent);
            const uint16_t high = shared_exponent_to_half((pixel >> 18) & 0x1FF, exponent);
            return Rgba16f{ rgb ? high : low, middle, rgb ? low : high, 0x3C00 };
        });
        break;
    }
    default:
        break;
    }
}

bool can_store_color_surface(SceGxmColorFormat format, HostPixels pixels) {
    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
    switch (base_format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
        return pixels == HostPixels::Rgba8;
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
        return pixels == HostPixels::Guest || pixels == HostPixels::Rgba8;
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10:
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9:
        return pixels == HostPixels::Rgba16f;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return pixels == HostPixels::Guest;
    default:
        if (get_image_format(format) != base_format)
            return pixels == (get_components(base_format).bytes == 1 ? HostPixels::Rgba8 : HostPixels::Rg16);
        return pixels == HostPixels::Guest && get_components(base_format).count != 0;
    }
}

bool holds_guest_bits(SceGxmColorFormat format, HostPixels pixels) {
    if (pixels != HostPixels::Guest)
        return false;

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
    const uint32_t swizzle = format & SCE_GXM_COLOR_SWIZZLE_MASK;
    switch (base_format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        return swizzle == SCE_GXM_COLOR_SWIZZLE3_RGB;
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
        return swizzle == SCE_GXM_COLOR_SWIZZLE4_RGBA;
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
        return swizzle == SCE_GXM_COLOR_SWIZZLE4_ARGB;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return swizzle == SCE_GXM_COLOR_SWIZZLE4_ABGR;
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return swizzle == SCE_GXM_COLOR_SWIZZLE3_BGR;
    default: {
        const uint32_t count = get_components(base_format).count;
        return count != 0 && get_component_order(format, count) == ComponentOrder{ 0, 1, 2, 3 };
    }
    }
}

bool is_stored_as_is(const SurfaceDesc &surface, HostPixels pixels) {
    return surface.layout == layout::Type::Linear && holds_guest_bits(surface.format, pixels);
}

void store_color_surface(const SurfaceDesc &surface, uint8_t *guest, HostPixels pixels, const uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect) {
    const SceGxmColorBaseFormat base_format = surface.base_format();
    const uint32_t swizzle = surface.format & SCE_GXM_COLOR_SWIZZLE_MASK;
    const uint32_t guest_bytes = gxm::bits_per_pixel(base_format) / 8;
    const uint32_t host_bytes = host_bytes_per_pixel(base_format, pixels);
    const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, guest_bytes };
    const bool plain_copy = holds_guest_bits(surface.format, pixels);

    if (plain_copy) {
        layout::from_linear(image, guest, linear, row_bytes, rect);
        return;
    }

    const Components components = get_components(base_format);
    const ComponentOrder order = get_component_order(surface.format, components.count);
    std::array<uint8_t, MAX_ROW_PIXELS * MAX_PIXEL_BYTES> row;
    const uint32_t x_end = std::min(rect.x + rect.width, MAX_ROW_PIXELS);
    for (uint32_t y = rect.y; y < rect.y + rect.height; y++) {
        const uint8_t *src = linear + static_cast<size_t>(y) * row_bytes + rect.x * host_bytes;
        uint8_t *dst = row.data() + rect.x * guest_bytes;
        if (components.count && pixels == HostPixels::Rgba8)
            order_rgba8_row(dst, src, x_end - rect.x, components.count, order);
        else if (pixels == HostPixels::Rg16)
            convert_row<uint16_t, uint32_t>(dst, src, x_end - rect.x, [](uint32_t c) { return c >> 16; });
        else if (components.count)
            order_row(dst, src, x_end - rect.x, components, order);
        else
            pack_row(dst, src, x_end - rect.x, base_format, swizzle, pixels);

        if (surface.layout == layout::Type::Swizzled) {
            // from_linear() goes over the whole image of a swizzled surface
            for (uint32_t x = rect.x; x < x_end; x++)
                std::memcpy(guest + layout::pixel_index(image, x, y) * guest_bytes, row.data() + x * guest_bytes, guest_bytes);
        } else {
            layout::from_linear(image, guest, row.data(), 0, { rect.x, y, x_end - rect.x, 1 });
        }
    }
}

void load_color_surface(const SurfaceDesc &surface, const uint8_t *guest, HostPixels pixels, uint8_t *linear, uint32_t row_bytes, const layout::Rect &rect) {
    const SceGxmColorBaseFormat base_format = surface.base_format();
    const uint32_t swizzle = surface.format & SCE_GXM_COLOR_SWIZZLE_MASK;
    const uint32_t guest_bytes = gxm::bits_per_pixel(base_format) / 8;
    const uint32_t host_bytes = host_bytes_per_pixel(base_format, pixels);
    const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, guest_bytes };

    if (holds_guest_bits(surface.format, pixels)) {
        layout::to_linear(image, guest, linear, row_bytes, rect);
        return;
    }

    const Components components = get_components(base_format);
    const ComponentOrder order = get_component_order(surface.format, components.count);
    // The guest component each host component comes from
    ComponentOrder guest_order{};
    for (uint32_t i = 0; i < components.count; i++)
        guest_order[order[i]] = static_cast<uint8_t>(i);

    std::array<uint8_t, MAX_ROW_PIXELS * MAX_PIXEL_BYTES> row;
    const uint32_t x_end = std::min(rect.x + rect.width, MAX_ROW_PIXELS);
    for (uint32_t y = rect.y; y < rect.y + rect.height; y++) {
        if (surface.layout == layout::Type::Swizzled) {
            // to_linear() goes over the whole image of a swizzled surface
            for (uint32_t x = rect.x; x < x_end; x++)
                std::memcpy(row.data() + x * guest_bytes, guest + layout::pixel_index(image, x, y) * guest_bytes, guest_bytes);
        } else {
            layout::to_linear(image, guest, row.data(), 0, { rect.x, y, x_end - rect.x, 1 });
        }

        const uint8_t *src = row.data() + rect.x * guest_bytes;
        uint8_t *dst = linear + static_cast<size_t>(y) * row_bytes + rect.x * host_bytes;
        if (components.count && pixels == HostPixels::Rgba8)
            load_rgba8_row(dst, src, x_end - rect.x, components.count, order);
        else if (pixels == HostPixels::Rg16)
            convert_row<uint32_t, uint16_t>(dst, src, x_end - rect.x, [](uint16_t green) { return static_cast<uint32_t>(green) << 16; });
        else if (components.count)
            order_row(dst, src, x_end - rect.x, components, guest_order);
        else
            unpack_row(dst, src, x_end - rect.x, base_format, swizzle, pixels);
    }
}

uint32_t host_stencil_offset(const SurfaceDesc &surface) {
    return surface.has_depth() ? surface.width * surface.height * static_cast<uint32_t>(sizeof(float)) : 0;
}

uint32_t host_stencil_row_bytes(const SurfaceDesc &surface) {
    return align(surface.width, 4);
}

uint32_t host_samples_size(const SurfaceDesc &surface) {
    return host_stencil_offset(surface) + (surface.has_stencil() ? host_stencil_row_bytes(surface) * surface.height : 0);
}

// The depth as a number of this many bits. The largest one stands for 1, the others are rounded down.
static uint32_t depth_to_fixed(float depth, uint32_t bits) {
    const float scale = static_cast<float>(1u << bits);
    return static_cast<uint32_t>(std::min(std::max(0.0f, depth) * scale, scale - 1.0f));
}

// The opposite of depth_to_fixed()
static float fixed_to_depth(uint32_t depth, uint32_t bits) {
    const uint32_t scale = 1u << bits;
    return depth == scale - 1 ? 1.0f : static_cast<float>(depth) / static_cast<float>(scale);
}

void store_depth_stencil(const SurfaceDesc &surface, uint8_t *guest, const uint8_t *host) {
    const uint32_t guest_bytes = bytes_per_sample(*surface.samples);
    const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, guest_bytes };
    const uint32_t width = std::min(surface.width, MAX_ROW_PIXELS);
    const uint32_t depth_row_bytes = surface.width * sizeof(float);
    const uint8_t *stencil = host + host_stencil_offset(surface);
    const uint32_t stencil_row_bytes = host_stencil_row_bytes(surface);

    if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32) {
        layout::from_linear(image, guest, host, depth_row_bytes, { 0, 0, width, surface.height });
        return;
    }
    if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8) {
        layout::from_linear(image, guest, stencil, stencil_row_bytes, { 0, 0, width, surface.height });
        return;
    }

    std::array<uint8_t, MAX_ROW_PIXELS * sizeof(uint32_t)> row;
    for (uint32_t y = 0; y < surface.height; y++) {
        const uint8_t *depth_row = host + static_cast<size_t>(y) * depth_row_bytes;
        if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_D16) {
            convert_row<uint16_t, float>(row.data(), depth_row, width, [](float depth) {
                return depth_to_fixed(depth, 16);
            });
        } else if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M) {
            // The mask is where the sign would be
            const uint32_t mask = surface.mask ? 0x80000000 : 0;
            convert_row<uint32_t, uint32_t>(row.data(), depth_row, width, [mask](uint32_t depth) {
                return (depth & 0x7FFFFFFF) | mask;
            });
        } else {
            const uint8_t *stencil_row = stencil + static_cast<size_t>(y) * stencil_row_bytes;
            for (uint32_t x = 0; x < width; x++) {
                float depth;
                std::memcpy(&depth, depth_row + x * sizeof(depth), sizeof(depth));
                const uint32_t sample = (static_cast<uint32_t>(stencil_row[x]) << 24) | depth_to_fixed(depth, 24);
                std::memcpy(row.data() + x * sizeof(sample), &sample, sizeof(sample));
            }
        }
        layout::from_linear(image, guest, row.data(), 0, { 0, y, width, 1 });
    }
}

void load_depth_stencil(const SurfaceDesc &surface, const uint8_t *guest, uint8_t *host) {
    const uint32_t guest_bytes = bytes_per_sample(*surface.samples);
    const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, guest_bytes };
    const uint32_t width = std::min(surface.width, MAX_ROW_PIXELS);
    const uint32_t depth_row_bytes = surface.width * sizeof(float);
    uint8_t *stencil = host + host_stencil_offset(surface);
    const uint32_t stencil_row_bytes = host_stencil_row_bytes(surface);

    if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32) {
        layout::to_linear(image, guest, host, depth_row_bytes, { 0, 0, width, surface.height });
        return;
    }
    if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8) {
        layout::to_linear(image, guest, stencil, stencil_row_bytes, { 0, 0, width, surface.height });
        return;
    }

    std::array<uint8_t, MAX_ROW_PIXELS * sizeof(uint32_t)> row;
    for (uint32_t y = 0; y < surface.height; y++) {
        layout::to_linear(image, guest, row.data(), 0, { 0, y, width, 1 });
        uint8_t *depth_row = host + static_cast<size_t>(y) * depth_row_bytes;
        if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_D16) {
            convert_row<float, uint16_t>(depth_row, row.data(), width, [](uint16_t depth) {
                return fixed_to_depth(depth, 16);
            });
        } else if (surface.samples == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M) {
            convert_row<uint32_t, uint32_t>(depth_row, row.data(), width, [](uint32_t depth) {
                return depth & 0x7FFFFFFF;
            });
        } else {
            convert_row<float, uint32_t>(depth_row, row.data(), width, [](uint32_t sample) {
                return fixed_to_depth(sample & 0xFFFFFF, 24);
            });
            convert_row<uint8_t, uint32_t>(stencil + static_cast<size_t>(y) * stencil_row_bytes, row.data(), width, [](uint32_t sample) {
                return sample >> 24;
            });
        }
    }
}

} // namespace renderer

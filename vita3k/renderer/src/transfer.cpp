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
#include <gxm/types.h>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/surface_layout.h>
#include <renderer/types.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#include <renderer/gl/state.h>

#include <algorithm>
#include <bit>

// keywords.h must be after tracy.h for msvc compiler
#include <util/keywords.h>

extern "C" {
#include <libswscale/swscale.h>
}

namespace renderer {

template <typename T, SceGxmTransferColorKeyMode mode, SceGxmTransferType src_type, SceGxmTransferType dst_type>
static void perform_transfer_copy_impl(MemState &mem, const SceGxmTransferImage &src, const SceGxmTransferImage &dst, uint32_t key_value, uint32_t key_mask) {
    const uint8_t *src_ptr = src.address.cast<uint8_t>().get(mem);
    uint8_t *dst_ptr = dst.address.cast<uint8_t>().get(mem);

    if (src.width == 0 || src.height == 0)
        return;

    auto compute_offset = [&](uint32_t dx, uint32_t dy, const SceGxmTransferImage &img, SceGxmTransferType type) -> int64_t {
        constexpr int64_t pixel_bytes = sizeof(T);
        if (type == SCE_GXM_TRANSFER_LINEAR) {
            return dy * static_cast<int64_t>(img.stride) + dx * pixel_bytes;
        } else if (type == SCE_GXM_TRANSFER_TILED) {
            // tiles are 32x32, you have the offset within the tile then the offset of the tile
            const int64_t stride_pixel = img.stride / pixel_bytes;
            const uint32_t texel_offset_in_tile = ((dy % 32) * 32) + (dx % 32);
            const int64_t tile_address = (stride_pixel / 32) * (dy / 32) + (dx / 32);

            return (tile_address * 1024 + texel_offset_in_tile) * pixel_bytes;
        } else {
            return layout::swizzled_index(dx, dy, img.width, img.height) * pixel_bytes;
        }
    };

    if constexpr (src_type == SCE_GXM_TRANSFER_LINEAR && dst_type == SCE_GXM_TRANSFER_LINEAR && mode == SCE_GXM_TRANSFER_COLORKEY_NONE) {
        const size_t row_bytes = static_cast<size_t>(src.width) * sizeof(T);
        if (src.stride == static_cast<int64_t>(row_bytes) && dst.stride == static_cast<int64_t>(row_bytes)) {
            memmove(dst_ptr + compute_offset(dst.x, dst.y, dst, dst_type),
                src_ptr + compute_offset(src.x, src.y, src, src_type), row_bytes * src.height);
            return;
        }
    }

    auto transfer_range = [&](const uint8_t *base, const SceGxmTransferImage &image, SceGxmTransferType type) {
        int64_t first = std::numeric_limits<int64_t>::max();
        int64_t last = std::numeric_limits<int64_t>::min();
        auto include = [&](uint32_t x, uint32_t y) {
            const int64_t offset = compute_offset(x, y, image, type);
            first = std::min(first, offset);
            last = std::max(last, offset);
        };
        if (type == SCE_GXM_TRANSFER_LINEAR) {
            include(image.x, image.y);
            include(image.x + src.width - 1, image.y);
            include(image.x, image.y + src.height - 1);
            include(image.x + src.width - 1, image.y + src.height - 1);
        } else {
            for (uint32_t dy = 0; dy < src.height; ++dy) {
                if (type == SCE_GXM_TRANSFER_SWIZZLED) {
                    for (uint32_t dx = 0; dx < src.width; ++dx)
                        include(image.x + dx, image.y + dy);
                } else {
                    include(image.x, image.y + dy);
                    include(image.x + src.width - 1, image.y + dy);
                }
            }
        }
        return std::pair{ reinterpret_cast<uintptr_t>(base + first), reinterpret_cast<uintptr_t>(base + last + sizeof(T)) };
    };
    const auto [src_begin, src_end] = transfer_range(src_ptr, src, src_type);
    const auto [dst_begin, dst_end] = transfer_range(dst_ptr, dst, dst_type);
    const bool overlaps = src_begin < dst_end && dst_begin < src_end;

    // Snapshot only the transferred pixels; copying whole strides can read padding or unrelated tiles.
    std::vector<T> src_copy;
    auto read_source = [&](int64_t offset) {
        T value;
        memcpy(&value, src_ptr + offset, sizeof(T));
        return value;
    };
    if (overlaps) {
        src_copy.resize(static_cast<size_t>(src.width) * src.height);
        for (uint32_t dy = 0; dy < src.height; ++dy) {
            for (uint32_t dx = 0; dx < src.width; ++dx)
                src_copy[static_cast<size_t>(dy) * src.width + dx] = read_source(compute_offset(src.x + dx, src.y + dy, src, src_type));
        }
    } else if constexpr (src_type == SCE_GXM_TRANSFER_LINEAR && dst_type == SCE_GXM_TRANSFER_LINEAR && mode == SCE_GXM_TRANSFER_COLORKEY_NONE) {
        for (uint32_t dy = 0; dy < src.height; ++dy) {
            memcpy(dst_ptr + compute_offset(dst.x, dst.y + dy, dst, dst_type),
                src_ptr + compute_offset(src.x, src.y + dy, src, src_type), static_cast<size_t>(src.width) * sizeof(T));
        }
        return;
    }

    for (uint32_t dy = 0; dy < src.height; dy++) {
        for (uint32_t dx = 0; dx < src.width; dx++) {
            // compute offset depending on the texture type used
            // the function compute_offset gets inlined
            const int64_t src_offset = compute_offset(src.x + dx, src.y + dy, src, src_type);
            const int64_t dst_offset = compute_offset(dst.x + dx, dst.y + dy, dst, dst_type);

            T value = overlaps ? src_copy[static_cast<size_t>(dy) * src.width + dx] : read_source(src_offset);
            if constexpr (mode == SCE_GXM_TRANSFER_COLORKEY_PASS) {
                if ((value & key_mask) != key_value)
                    continue;
            } else if constexpr (mode == SCE_GXM_TRANSFER_COLORKEY_REJECT) {
                if ((value & key_mask) == key_value)
                    continue;
            }

            memcpy(dst_ptr + dst_offset, &value, sizeof(T));
        }
    }
}

template <typename T, SceGxmTransferColorKeyMode mode, SceGxmTransferType src_type>
static void perform_transfer_copy_dst_type(MemState &mem, const SceGxmTransferImage &src, const SceGxmTransferImage &dst, SceGxmTransferType dst_type, uint32_t key_value, uint32_t key_mask) {
    switch (dst_type) {
    case SCE_GXM_TRANSFER_LINEAR:
        perform_transfer_copy_impl<T, mode, src_type, SCE_GXM_TRANSFER_LINEAR>(mem, src, dst, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_SWIZZLED:
        perform_transfer_copy_impl<T, mode, src_type, SCE_GXM_TRANSFER_SWIZZLED>(mem, src, dst, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_TILED:
        perform_transfer_copy_impl<T, mode, src_type, SCE_GXM_TRANSFER_TILED>(mem, src, dst, key_value, key_mask);
        break;
    default:
        LOG_ERROR("Unknown transfer key mode {}", fmt::underlying(mode));
        break;
    }
}

template <typename T, SceGxmTransferColorKeyMode mode>
static void perform_transfer_copy_src_type(MemState &mem, const SceGxmTransferImage &src, const SceGxmTransferImage &dst, SceGxmTransferType src_type, SceGxmTransferType dst_type, uint32_t key_value, uint32_t key_mask) {
    switch (src_type) {
    case SCE_GXM_TRANSFER_LINEAR:
        perform_transfer_copy_dst_type<T, mode, SCE_GXM_TRANSFER_LINEAR>(mem, src, dst, dst_type, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_SWIZZLED:
        perform_transfer_copy_dst_type<T, mode, SCE_GXM_TRANSFER_SWIZZLED>(mem, src, dst, dst_type, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_TILED:
        perform_transfer_copy_dst_type<T, mode, SCE_GXM_TRANSFER_TILED>(mem, src, dst, dst_type, key_value, key_mask);
        break;
    default:
        LOG_ERROR("Unknown transfer key mode {}", fmt::underlying(mode));
        break;
    }
}

template <typename T>
static void perform_transfer_copy_mode(MemState &mem, const SceGxmTransferImage &src, const SceGxmTransferImage &dst, SceGxmTransferType src_type, SceGxmTransferType dst_type, uint32_t key_value, uint32_t key_mask, SceGxmTransferColorKeyMode mode) {
    switch (mode) {
    case SCE_GXM_TRANSFER_COLORKEY_NONE:
        perform_transfer_copy_src_type<T, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_COLORKEY_PASS:
        perform_transfer_copy_src_type<T, SCE_GXM_TRANSFER_COLORKEY_PASS>(mem, src, dst, src_type, dst_type, key_value, key_mask);
        break;
    case SCE_GXM_TRANSFER_COLORKEY_REJECT:
        perform_transfer_copy_src_type<T, SCE_GXM_TRANSFER_COLORKEY_REJECT>(mem, src, dst, src_type, dst_type, key_value, key_mask);
        break;
    default:
        LOG_ERROR("Unknown transfer key mode {}", fmt::underlying(mode));
        break;
    }
}

// The memory a transfer image can use. The rows go backwards when the stride is negative.
static std::pair<Address, Address> image_range(const SceGxmTransferImage &image, SceGxmTransferType type) {
    const Address address = image.address.address();
    const uint32_t bytes_per_pixel = (gxm::get_bits_per_pixel(image.format) + 7) / 8;
    const uint32_t right = image.x + image.width;
    const uint32_t bottom = image.y + image.height;
    if (type == SCE_GXM_TRANSFER_SWIZZLED)
        return { address, address + std::min(image.width, image.height) * std::bit_ceil(std::max(right, bottom)) * bytes_per_pixel };

    // A tile is used whole
    const uint32_t row_height = type == SCE_GXM_TRANSFER_TILED ? layout::TILE_SIZE : 1;
    const uint32_t row_bytes = align(right, row_height) * row_height * bytes_per_pixel;
    // The last row only takes its own pixels
    const uint32_t rows = std::max(align(bottom, row_height) / row_height, 1u);
    const uint32_t bytes = (rows - 1) * std::abs(image.stride) * row_height + row_bytes;
    if (image.stride < 0)
        return { address - std::min(address, bytes), address + row_bytes };
    // The pixels before the image in its first row can belong to something else
    const uint32_t left = type == SCE_GXM_TRANSFER_LINEAR ? image.x * bytes_per_pixel : 0;
    return { address + image.y / row_height * row_height * image.stride + left, address + bytes };
}

// Runs a transfer now, or after the queued work that writes to its images and the queued transfers. The surface at
// filled already has the pixels it writes.
static void run_transfer(State &renderer, MemState &mem, const SceGxmTransferImage &src, SceGxmTransferType src_type,
    const SceGxmTransferImage &dst, SceGxmTransferType dst_type, std::function<void()> &&transfer, Address filled = 0) {
    const auto [src_begin, src_end] = image_range(src, src_type);
    const auto [dst_begin, dst_end] = image_range(dst, dst_type);
    const auto [src_stored_begin, src_stored_end] = store_skipped_surfaces(renderer, mem, src_begin, src_end);
    const auto [dst_stored_begin, dst_stored_end] = store_skipped_surfaces(renderer, mem, dst_begin, dst_end);
    // Without surface sync, a surface that can't be protected keeps what the GPU drew, its memory may never have had it
    if (renderer.can_protect_memory || !renderer.disable_surface_sync)
        renderer.surface_writes.mark_written(dst_begin, dst_end, filled);
    if (renderer.completions.has_transfer() || renderer.completions.overlaps(src_stored_begin, src_stored_end)
        || renderer.completions.overlaps(dst_stored_begin, dst_stored_end))
        renderer.completions.push(HostWork{ std::move(transfer), dst_begin, dst_end, true });
    else
        transfer();
}

// The transfer writes every pixel of the linear image dst
static void overwrite_samples(State &renderer, const SceGxmTransferImage &dst) {
    if (const std::optional<ColorSurfaceDesc> memory = describe_transfer(dst))
        renderer.surface_writes.overwrite_samples(*memory);
}

COMMAND(handle_transfer_copy) {
    TRACY_FUNC_COMMANDS(handle_transfer_copy);
    const uint32_t colorKeyValue = helper.pop<uint32_t>();
    const uint32_t colorKeyMask = helper.pop<uint32_t>();
    SceGxmTransferColorKeyMode colorKeyMode = helper.pop<SceGxmTransferColorKeyMode>();
    const std::shared_ptr<const SceGxmTransferImage[]> images(helper.pop<SceGxmTransferImage *>());
    const SceGxmTransferFormat src_fmt = images[0].format;
    const SceGxmTransferFormat dst_fmt = images[1].format;
    SceGxmTransferType src_type = helper.pop<SceGxmTransferType>();
    SceGxmTransferType dst_type = helper.pop<SceGxmTransferType>();

    if (src_fmt != dst_fmt) {
        LOG_ERROR_ONCE("Unhandled format conversion from 0x{:0X} to 0x{:0X}", fmt::underlying(src_fmt), fmt::underlying(dst_fmt));
        return;
    }

    if (colorKeyMode != SCE_GXM_TRANSFER_COLORKEY_NONE && src_fmt != SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR) {
        LOG_ERROR_ONCE("Transfer copy with non-zero key mask not handled for format 0x{:0X}", fmt::underlying(src_fmt));
    }

    std::function<void()> copy_operation = [=, &mem]() {
        const SceGxmTransferImage &src = images[0];
        const SceGxmTransferImage &dst = images[1];

        // Get bits per pixel of the image
        const uint32_t bpp = gxm::get_bits_per_pixel(src.format);

        // use a specialized function for each type (more optimized)
        switch (bpp) {
        case 8:
            perform_transfer_copy_src_type<uint8_t, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask);
            break;
        case 16:
            perform_transfer_copy_src_type<uint16_t, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask);
            break;
        case 24:
            perform_transfer_copy_src_type<std::array<uint8_t, 3>, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask);
            break;
        case 32:
            perform_transfer_copy_mode<uint32_t>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask, colorKeyMode);
            break;
        case 64:
            perform_transfer_copy_src_type<uint64_t, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask);
            break;
        case 128:
            perform_transfer_copy_src_type<std::array<uint64_t, 2>, SCE_GXM_TRANSFER_COLORKEY_NONE>(mem, src, dst, src_type, dst_type, colorKeyValue, colorKeyMask);
            break;
        }
    };

    if (dst_type == SCE_GXM_TRANSFER_LINEAR && colorKeyMode == SCE_GXM_TRANSFER_COLORKEY_NONE)
        overwrite_samples(renderer, images[1]);
    run_transfer(renderer, mem, images[0], src_type, images[1], dst_type, std::move(copy_operation));
}

COMMAND(handle_transfer_downscale) {
    TRACY_FUNC_COMMANDS(handle_transfer_downscale);
    const std::shared_ptr<SceGxmTransferImage> src(helper.pop<SceGxmTransferImage *>());
    const std::shared_ptr<SceGxmTransferImage> dst(helper.pop<SceGxmTransferImage *>());

    if (src->format != dst->format) {
        LOG_ERROR_ONCE("Unhandled format conversion from 0x{:0X} to 0x{:0X}", fmt::underlying(src->format), fmt::underlying(dst->format));
        return;
    }

    // adjust the x/y value
    const uint32_t pixel_bytes = gxm::get_bits_per_pixel(src->format) / 8;
    src->address = (src->address.cast<uint8_t>() + src->y * src->stride + src->x * pixel_bytes).cast<void>();
    dst->address = (dst->address.cast<uint8_t>() + dst->y * dst->stride + dst->x * pixel_bytes).cast<void>();
    src->x = src->y = dst->x = dst->y = 0;

    // only rgb formats are supported by the PS Vita for downscaling
    std::function<void()> downscale_operation = [&mem, src, dst]() {
        AVPixelFormat pixel_fmt = AV_PIX_FMT_NONE;
        switch (src->format) {
        case SCE_GXM_TRANSFER_FORMAT_U5U6U5_BGR:
            pixel_fmt = AV_PIX_FMT_RGB565LE;
            break;
        case SCE_GXM_TRANSFER_FORMAT_U8U8U8_BGR:
            pixel_fmt = AV_PIX_FMT_RGB24;
            break;
        case SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR:
            pixel_fmt = AV_PIX_FMT_RGBA;
            break;
        default:
            break;
        }

        uint8_t *src_ptr = src->address.cast<uint8_t>().get(mem);
        uint8_t *dst_ptr = dst->address.cast<uint8_t>().get(mem);

        if (pixel_fmt != AV_PIX_FMT_NONE && src->stride > 0 && dst->stride > 0) {
            // use ffmpeg with the avg filter
            SwsContext *ctx = sws_getContext(src->width, src->height, pixel_fmt, dst->width, dst->height, pixel_fmt, SWS_AREA, nullptr, nullptr, nullptr);
            if (ctx == nullptr) {
                LOG_ERROR("Failed to get ffmpeg context for format 0x{:0X}", fmt::underlying(src->format));
            } else {
                sws_scale(ctx, &src_ptr, &src->stride, 0, src->height, &dst_ptr, &dst->stride);
                sws_freeContext(ctx);
            }

        } else {
            // fallback, not (entirely) supported by ffmpeg
            // slow and not entirely accurate (nearest instead of average) fallback

            auto perform_downscale = [&]<typename T>(T type) {
                for (size_t y = 0; y < dst->height; y++) {
                    // stride is in bytes
                    T *src_line = reinterpret_cast<T *>(src_ptr + static_cast<size_t>(src->stride) * y * 2);
                    T *dst_line = reinterpret_cast<T *>(dst_ptr + static_cast<size_t>(dst->stride) * y);
                    for (size_t x = 0; x < dst->width; x++) {
                        dst_line[x] = src_line[2 * x];
                    }
                }
            };
            switch (gxm::get_bits_per_pixel(src->format)) {
            case 8:
                perform_downscale(uint8_t());
                break;
            case 16:
                perform_downscale(uint16_t());
                break;
            case 24:
                perform_downscale(std::array<uint8_t, 3>());
                break;
            case 32:
                perform_downscale(uint32_t());
                break;
            default:
                // should not happen
                LOG_ERROR("Unhandled format 0x{:0X}", fmt::underlying(src->format));
                break;
            }
        }
    };

    overwrite_samples(renderer, *dst);
    run_transfer(renderer, mem, *src, SCE_GXM_TRANSFER_LINEAR, *dst, SCE_GXM_TRANSFER_LINEAR, std::move(downscale_operation));
}

COMMAND(handle_transfer_fill) {
    TRACY_FUNC_COMMANDS(handle_transfer_fill);
    const uint32_t fill_color = helper.pop<uint32_t>();
    const std::shared_ptr<const SceGxmTransferImage> dest(helper.pop<SceGxmTransferImage *>());

    Address filled = 0;
    std::shared_ptr<SurfaceTracking> tracking;
    if (renderer.current_backend == Backend::OpenGL) {
        // Before the fill changes the texture, which has fewer pixels than guest memory below 1x
        const auto [begin, end] = image_range(*dest, SCE_GXM_TRANSFER_LINEAR);
        store_skipped_surfaces(renderer, mem, begin, end);
        auto &gl_state = dynamic_cast<gl::GLState &>(renderer);
        filled = gl_state.surface_cache.transfer_fill(gl_state, *dest, fill_color);
        if (filled)
            tracking = renderer.surface_writes.get_tracking(filled);
    }

    std::function<void()> fill_operation = [&mem, dest, fill_color, tracking]() {
        const uint32_t bytes_per_pixel = (gxm::get_bits_per_pixel(dest->format) + 7) >> 3;
        if (fill_color == 0) {
            const size_t row_bytes = static_cast<size_t>(dest->width) * bytes_per_pixel;
            for (uint32_t y = 0; y < dest->height; y++) {
                const auto dest_offset = (dest->x * bytes_per_pixel) + ((y + dest->y) * dest->stride);
                memset(reinterpret_cast<uint8_t *>(dest->address.get(mem)) + dest_offset, 0, row_bytes);
            }
        } else {
            for (uint32_t y = 0; y < dest->height; y++) {
                for (uint32_t x = 0; x < dest->width; x++) {
                    const auto dest_offset = ((x + dest->x) * bytes_per_pixel) + ((y + dest->y) * dest->stride);
                    auto dest_ptr = reinterpret_cast<uint8_t *>(dest->address.get(mem)) + dest_offset;
                    memcpy(dest_ptr, &fill_color, bytes_per_pixel);
                }
            }
        }
        // The fill ended the protection, and the next CPU write must be seen
        if (tracking && !tracking->tracked)
            track_surface(mem, tracking);
    };

    overwrite_samples(renderer, *dest);
    run_transfer(renderer, mem, *dest, SCE_GXM_TRANSFER_LINEAR, *dest, SCE_GXM_TRANSFER_LINEAR, std::move(fill_operation), filled);
}

} // namespace renderer

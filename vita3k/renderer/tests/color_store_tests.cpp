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

#include <gtest/gtest.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/state.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace renderer;

namespace {

constexpr uint8_t SENTINEL = 0xA5;

// Stores the one pixel host holds and returns its guest bytes as a little endian word
template <typename Host>
uint64_t store_pixel(SceGxmColorFormat format, HostPixels pixels, const Host &host) {
    const SurfaceDesc surface{ 0, 1, 1, 1, layout::Type::Linear, format };
    std::array<uint8_t, 16> guest;
    guest.fill(SENTINEL);
    EXPECT_TRUE(can_store_color_surface(format, pixels));
    store_color_surface(surface, guest.data(), pixels, reinterpret_cast<const uint8_t *>(&host), sizeof(host), { 0, 0, 1, 1 });

    const size_t bytes = gxm::bits_per_pixel(gxm::get_base_format(format)) / 8;
    EXPECT_TRUE(std::all_of(guest.begin() + bytes, guest.end(), [](uint8_t byte) { return byte == SENTINEL; }));
    uint64_t value = 0;
    std::memcpy(&value, guest.data(), bytes);
    return value;
}

// Red 0x01, green 0x40, blue 0x81 and alpha 0xFE
constexpr std::array<uint8_t, 4> RGBA8{ 0x01, 0x40, 0x81, 0xFE };
// The same color divided by 255, as half floats
constexpr std::array<uint16_t, 4> RGBA16F{ 0x1C04, 0x3404, 0x380C, 0x3BF8 };

} // namespace

TEST(color_store, reads_surface_across_noncontiguous_guest_pages) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t page_size = mem.host_page_size;
    const uint32_t size = 2 * page_size;
    const Address address = alloc(mem, size, "surface", page_size);
    ASSERT_NE(address, 0u);
    std::vector<uint8_t> external_storage(size);
    uint8_t *external = external_storage.data() + (page_size - reinterpret_cast<uintptr_t>(external_storage.data()) % page_size) % page_size;
    ASSERT_TRUE(add_external_mapping(mem, address + page_size, page_size, external));

    std::vector<uint8_t> expected(size);
    for (uint32_t i = 0; i < size; i++)
        expected[i] = static_cast<uint8_t>((i / page_size) * 97 + i % 251);
    ASSERT_TRUE(write_guest_memory(mem, address, expected.data(), size));
    const SurfaceDesc surface{ address, 16, size / 64, 16, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR };
    const auto pixels = read_surface_memory(mem, surface);
    ASSERT_TRUE(pixels);
    EXPECT_EQ(*pixels, expected);

    EXPECT_TRUE(remove_external_mapping(mem, external, page_size));
    deallocate(mem, address);
    deinit_mem(mem);
}

TEST(color_store, rejects_invalid_surface_memory) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const SurfaceDesc surface{ 0, 16, 16, 16, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR };
    EXPECT_FALSE(read_surface_memory(mem, surface));
    deinit_mem(mem);
}

TEST(color_store, reads_surface_after_resolving_guest_memory_protection) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const Address address = alloc(mem, mem.host_page_size, "surface", mem.host_page_size);
    ASSERT_NE(address, 0u);

    std::vector<uint8_t> expected(16 * 16 * 4);
    for (size_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<uint8_t>(i);
    ASSERT_TRUE(write_guest_memory(mem, address, expected.data(), static_cast<uint32_t>(expected.size())));

    bool resolved = false;
    ASSERT_TRUE(add_protect(mem, address, mem.host_page_size, MemPerm::None, [](Address, bool) { return true; }, [&resolved](Address, bool) { resolved = true; }));

    const SurfaceDesc surface{ address, 16, 16, 16, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR };
    const auto pixels = read_surface_memory(mem, surface);
    ASSERT_TRUE(pixels);
    EXPECT_EQ(*pixels, expected);
    EXPECT_TRUE(resolved);

    deallocate(mem, address);
    deinit_mem(mem);
}

// The expected words are the output of the render_store_encodings and render_surface_formats hardware tests
TEST(color_store, component_formats) {
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, HostPixels::Guest, RGBA8), 0xFE814001);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB, HostPixels::Guest, RGBA8), 0xFE014081);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8U8_RGBA, HostPixels::Guest, RGBA8), 0x014081FE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8U8_BGRA, HostPixels::Guest, RGBA8), 0x814001FE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8_BGR, HostPixels::Rgba8, RGBA8), 0x814001);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8U8_RGB, HostPixels::Rgba8, RGBA8), 0x014081);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8_A, HostPixels::Rgba8, RGBA8), 0xFE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8_RA, HostPixels::Rgba8, RGBA8), 0x01FE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8_AR, HostPixels::Rgba8, RGBA8), 0xFE01);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_S8_A, HostPixels::Rgba8, RGBA8), 0xFE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_S8S8_RA, HostPixels::Rgba8, RGBA8), 0x01FE);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_S8S8_AR, HostPixels::Rgba8, RGBA8), 0xFE01);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F16_G, HostPixels::Rg16, std::array<uint16_t, 2>{ 0x1C04, 0x3404 }), 0x3404);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8_GR, HostPixels::Guest, std::array<uint8_t, 2>{ 0x01, 0x40 }), 0x4001);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U8_RG, HostPixels::Guest, std::array<uint8_t, 2>{ 0x01, 0x40 }), 0x0140);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F16F16_GR, HostPixels::Guest, std::array<uint16_t, 2>{ 0x1C04, 0x3404 }), 0x34041C04);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F16F16_RG, HostPixels::Guest, std::array<uint16_t, 2>{ 0x1C04, 0x3404 }), 0x1C043404);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F16F16F16F16_ABGR, HostPixels::Guest, RGBA16F), 0x3BF8380C34041C04);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F32F32_GR, HostPixels::Guest, std::array<uint32_t, 2>{ 0x3B808000, 0x3E808000 }), 0x3E8080003B808000);
}

TEST(color_store, packed_formats) {
    // Red 0x20, green 0x40, blue 0xC0 and alpha 0x80
    const std::array<uint8_t, 4> rgba8{ 0x20, 0x40, 0xC0, 0x80 };
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_ABGR, HostPixels::Rgba8, rgba8), 0x8C42);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_ARGB, HostPixels::Rgba8, rgba8), 0x824C);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_RGBA, HostPixels::Rgba8, RGBA8), 0x048F);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_ABGR, HostPixels::Guest, uint16_t{ 0x24C8 }), 0x8C42);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_RGBA, HostPixels::Guest, uint16_t{ 0x048F }), 0x048F);
    // 4 bits keep the top of 8 bits, without rounding
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U4U4U4U4_ABGR, HostPixels::Rgba8, std::array<uint8_t, 4>{ 0x1F, 0x3F, 0x7F, 0xFF }), 0xF731);

    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U5U6U5_RGB, HostPixels::Guest, uint16_t{ 0x2218 }), 0x2218);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U5U6U5_BGR, HostPixels::Guest, uint16_t{ 0x2218 }), 0xC204);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U5U6U5_BGR, HostPixels::Rgba8, std::array<uint8_t, 4>{ 0x1F, 0x3F, 0x7F, 0xFF }), 0x79E3);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U5U6U5_RGB, HostPixels::Rgba8, std::array<uint8_t, 4>{ 0x1F, 0x3F, 0x7F, 0xFF }), 0x19EF);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U1U5U5U5_ABGR, HostPixels::Rgba8, std::array<uint8_t, 4>{ 0x1F, 0x3F, 0x7F, 0xFF }), 0xBCE3);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U1U5U5U5_ABGR, HostPixels::Guest, uint16_t{ 0x9118 }), 0xE104);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U5U5U5U1_RGBA, HostPixels::Guest, uint16_t{ 0x8010 }), 0x0021);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U8U3U3U2_ARGB, HostPixels::Rgba8, std::array<uint8_t, 4>{ 0x40, 0x81, 0xFE, 0x01 }), 0x0153);

    // Red 0, green 0x1C, blue 0x202 and alpha 3
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U10U10U10U2_RGBA, HostPixels::Guest, uint32_t{ 0xE0207000 }), 0x0001C80B);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U2U10U10U10_ARGB, HostPixels::Guest, uint32_t{ 0xE0207000 }), 0xC0007202);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U2U10U10U10_ABGR, HostPixels::Guest, uint32_t{ 0xE0207000 }), 0xE0207000);
}

TEST(color_store, packed_float_formats) {
    // Red 0x1C0, green 0x340 and blue 0x1C0, with red in the low bits
    const uint32_t b10g11r11 = (0x1C0u << 22) | (0x340u << 11) | 0x1C0u;
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F11F11F10_RGB, HostPixels::Guest, b10g11r11), 0x380D01C0);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_F10F11F11_BGR, HostPixels::Guest, b10g11r11), b10g11r11);

    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U2F10F10F10_ABGR, HostPixels::Rgba16f, RGBA16F), 0xDC0680E0);
    // Negative numbers are stored as 0, a NaN keeps its top bits with the lowest one set
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U2F10F10F10_ABGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0xBC00, 0x7C01, 0x7C40, 0x7C01 }), (0x3E3u << 20) | (0x3E1u << 10));
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_U2F10F10F10_ABGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0, 0, 0, 0x3400 }), 0x40000000);

    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x0000, 0x2707, 0x3804, 0x3A06 }), 0x7C041C00);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, RGBA16F), 0x7C0D0002);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x1C04, 0x380C, 0x3C00, 0 }), 0x84010201);
    // From render_store_shared_exponent: zero, small and negative numbers, and infinity
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0, 0, 0, 0 }), 0x04020100);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x0080, 0x0100, 0x0200, 0 }), 0x06028120);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x0080, 0x0100, 0x0400, 0 }), 0x14014090);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x3C00, 0, 0, 0 }), 0x80000100);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0xBC00, 0x3C00, 0xFBFF, 0 }), 0xF8000000);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x7C00, 0x3C00, 0x7BFF, 0 }), 0xFBFC01FF);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x7BFF, 0, 0, 0 }), 0xF80001FF);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, HostPixels::Rgba16f, std::array<uint16_t, 4>{ 0x7E00, 0x3C00, 0, 0 }), 0x80020000);
    EXPECT_EQ(store_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_RGB, HostPixels::Rgba16f, RGBA16F), 0x78090103);
}

// The numbers are mantissa * 2^(exponent - 24)
TEST(color_store, loads_shared_exponents) {
    const auto load_pixel = [](SceGxmColorFormat format, uint32_t guest) {
        const SurfaceDesc surface{ 0, 1, 1, 1, layout::Type::Linear, format };
        std::array<uint16_t, 4> host{};
        load_color_surface(surface, reinterpret_cast<const uint8_t *>(&guest), HostPixels::Rgba16f, reinterpret_cast<uint8_t *>(host.data()), sizeof(host), { 0, 0, 1, 1 });
        return host;
    };
    using Rgba16f = std::array<uint16_t, 4>;
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, 0x7C0D0002), (Rgba16f{ 0x1C00, 0x3400, 0x380C, 0x3C00 }));
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_RGB, 0x7C0D0002), (Rgba16f{ 0x380C, 0x3400, 0x1C00, 0x3C00 }));
    // Zero, the smallest exponents and the largest number
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, 0xF8000000), (Rgba16f{ 0, 0, 0, 0x3C00 }));
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, 0x1FEu << 18), (Rgba16f{ 0, 0, 0x01FE, 0x3C00 }));
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, (1u << 27) | (0x1FEu << 18)), (Rgba16f{ 0, 0, 0x03FC, 0x3C00 }));
    EXPECT_EQ(load_pixel(SCE_GXM_COLOR_FORMAT_SE5M9M9M9_BGR, 0xFFFFFFFF), (Rgba16f{ 0x7BFC, 0x7BFC, 0x7BFC, 0x3C00 }));
}

// Every guest pixel is stored again as it was loaded. SE5M9M9M9 isn't here, small numbers change with each store.
TEST(color_store, load_and_store_keep_the_pixels) {
    // The formats that lose bits when they are stored, or that have another order on the host
    constexpr std::array formats{
        SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB, SCE_GXM_COLOR_FORMAT_U8U8U8U8_RGBA, SCE_GXM_COLOR_FORMAT_U8U8U8U8_BGRA,
        SCE_GXM_COLOR_FORMAT_U8U8U8_BGR, SCE_GXM_COLOR_FORMAT_U8U8U8_RGB, SCE_GXM_COLOR_FORMAT_U8U8_RG, SCE_GXM_COLOR_FORMAT_F16F16_RG,
        SCE_GXM_COLOR_FORMAT_U8_A, SCE_GXM_COLOR_FORMAT_U8U8_RA, SCE_GXM_COLOR_FORMAT_U8U8_AR,
        SCE_GXM_COLOR_FORMAT_S8_A, SCE_GXM_COLOR_FORMAT_S8S8_RA, SCE_GXM_COLOR_FORMAT_S8S8_AR,
        SCE_GXM_COLOR_FORMAT_U16_G, SCE_GXM_COLOR_FORMAT_S16_G, SCE_GXM_COLOR_FORMAT_F16_G,
        SCE_GXM_COLOR_FORMAT_F16F16F16F16_ARGB, SCE_GXM_COLOR_FORMAT_F16F16F16F16_RGBA, SCE_GXM_COLOR_FORMAT_F16F16F16F16_BGRA, SCE_GXM_COLOR_FORMAT_F32F32_RG,
        SCE_GXM_COLOR_FORMAT_U4U4U4U4_ABGR, SCE_GXM_COLOR_FORMAT_U4U4U4U4_ARGB, SCE_GXM_COLOR_FORMAT_U4U4U4U4_RGBA, SCE_GXM_COLOR_FORMAT_U4U4U4U4_BGRA,
        SCE_GXM_COLOR_FORMAT_U5U6U5_BGR, SCE_GXM_COLOR_FORMAT_U5U6U5_RGB, SCE_GXM_COLOR_FORMAT_U1U5U5U5_ABGR, SCE_GXM_COLOR_FORMAT_U1U5U5U5_ARGB,
        SCE_GXM_COLOR_FORMAT_U5U5U5U1_RGBA, SCE_GXM_COLOR_FORMAT_U5U5U5U1_BGRA, SCE_GXM_COLOR_FORMAT_U8U3U3U2_ARGB, SCE_GXM_COLOR_FORMAT_U2U10U10U10_ABGR,
        SCE_GXM_COLOR_FORMAT_U2U10U10U10_ARGB, SCE_GXM_COLOR_FORMAT_U10U10U10U2_RGBA, SCE_GXM_COLOR_FORMAT_U10U10U10U2_BGRA, SCE_GXM_COLOR_FORMAT_F11F11F10_RGB,
        SCE_GXM_COLOR_FORMAT_F10F11F11_BGR, SCE_GXM_COLOR_FORMAT_U2F10F10F10_ABGR, SCE_GXM_COLOR_FORMAT_U2F10F10F10_ARGB, SCE_GXM_COLOR_FORMAT_F10F10F10U2_RGBA,
        SCE_GXM_COLOR_FORMAT_F10F10F10U2_BGRA
    };
    constexpr uint32_t size = 256;
    for (const SceGxmColorFormat format : formats) {
        const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
        const SurfaceDesc surface{ 0, size, size, size, layout::Type::Tiled, format };
        std::vector<uint8_t> guest(surface.end());
        // Every value of a pixel of 2 bytes, and many of the larger ones
        for (uint32_t i = 0; i < guest.size() / sizeof(uint32_t); i++) {
            uint32_t value = ((2 * i + 1) << 16) | (2 * i);
            if (gxm::bits_per_pixel(base_format) != 16)
                value = i * 0x9E3779B1u;
            // The store changes NaNs, so make them infinities
            if (base_format == SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10) {
                const bool alpha_low = format == SCE_GXM_COLOR_FORMAT_F10F10F10U2_RGBA || format == SCE_GXM_COLOR_FORMAT_F10F10F10U2_BGRA;
                for (uint32_t shift = alpha_low ? 2 : 0; shift < 30; shift += 10) {
                    if (((value >> shift) & 0x3E0) == 0x3E0)
                        value &= ~(0x1Fu << shift);
                }
            }
            std::memcpy(guest.data() + i * sizeof(value), &value, sizeof(value));
        }

        for (const HostPixels pixels : { HostPixels::Guest, HostPixels::Rgba8, HostPixels::Rg16, HostPixels::Rgba16f }) {
            if (!can_store_color_surface(format, pixels))
                continue;
            const uint32_t row_bytes = size * host_bytes_per_pixel(base_format, pixels);
            std::vector<uint8_t> host(static_cast<size_t>(row_bytes) * size);
            std::vector<uint8_t> stored(guest.size());
            load_color_surface(surface, guest.data(), pixels, host.data(), row_bytes, { 0, 0, size, size });
            store_color_surface(surface, stored.data(), pixels, host.data(), row_bytes, { 0, 0, size, size });

            EXPECT_EQ(stored, guest) << std::hex << format;
        }
    }
}

// A rectangle of a surface with a stride bigger than its width only stores and loads its own pixels, in every layout
TEST(color_store, uses_only_the_rectangle) {
    for (const layout::Type type : { layout::Type::Linear, layout::Type::Tiled, layout::Type::Swizzled }) {
        for (const SceGxmColorFormat format : { SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB }) {
            const bool swizzled = type == layout::Type::Swizzled;
            const uint32_t width = swizzled ? 64 : 40;
            const SurfaceDesc surface{ 0, width, 32, swizzled ? width : 64, type, format };
            std::vector<uint32_t> host(static_cast<size_t>(width) * surface.height);
            for (uint32_t i = 0; i < host.size(); i++)
                host[i] = 0xFF000000 | i;

            std::vector<uint8_t> guest(surface.end() + 64, SENTINEL);
            const layout::Rect rect{ 3, 5, 34, 20 };
            store_color_surface(surface, guest.data(), HostPixels::Guest, reinterpret_cast<const uint8_t *>(host.data()), width * 4, rect);

            std::vector<uint8_t> expected(guest.size(), SENTINEL);
            const layout::Image image{ type, width, surface.height, surface.stride, 4 };
            for (uint32_t y = rect.y; y < rect.y + rect.height; y++) {
                for (uint32_t x = rect.x; x < rect.x + rect.width; x++) {
                    uint32_t pixel = host[y * width + x];
                    if (format == SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB)
                        pixel = (pixel & 0xFF00FF00) | ((pixel & 0xFF) << 16) | ((pixel >> 16) & 0xFF);
                    std::memcpy(expected.data() + layout::pixel_index(image, x, y) * 4, &pixel, 4);
                }
            }
            EXPECT_EQ(guest, expected);

            // The host rows can be longer than the surface
            const uint32_t row_pixels = width + 4;
            const uint32_t untouched = SENTINEL * 0x01010101u;
            std::vector<uint32_t> loaded(static_cast<size_t>(row_pixels) * surface.height, untouched);
            load_color_surface(surface, guest.data(), HostPixels::Guest, reinterpret_cast<uint8_t *>(loaded.data()), row_pixels * 4, rect);
            std::vector<uint32_t> expected_host(loaded.size(), untouched);
            for (uint32_t y = rect.y; y < rect.y + rect.height; y++)
                std::copy_n(&host[y * width + rect.x], rect.width, &expected_host[y * row_pixels + rect.x]);
            EXPECT_EQ(loaded, expected_host);
        }
    }
}

TEST(color_store, covers_all_the_pixels) {
    const SurfaceDesc wide{ 0x1000, 64, 64, 64, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(wide.covers(wide));

    // The same rows, but not all of their pixels
    SurfaceDesc narrow = wide;
    narrow.width = 32;
    EXPECT_FALSE(narrow.covers(wide));
    EXPECT_TRUE(wide.covers(narrow));
    EXPECT_TRUE(narrow.covers(narrow));

    // The rows end at the same address, half of each row belongs to no pixel
    const SurfaceDesc half_rows{ 0x1000, 64, 64, 128, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_R5G6B5 };
    EXPECT_FALSE(half_rows.covers(wide));
    // The same bytes of each row, with half as many pixels of twice the size
    const SurfaceDesc larger_pixels{ 0x1000, 32, 64, 64, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(larger_pixels.covers(half_rows));
    EXPECT_TRUE(half_rows.covers(larger_pixels));
    // Pixels of one byte that start 3 bytes before the ones of the other surface
    SurfaceDesc bytes{ 0x1000 - 3, 259, 64, 512, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_U8_R };
    SurfaceDesc padded = wide;
    padded.stride = 128;
    EXPECT_TRUE(bytes.covers(padded));
    EXPECT_TRUE(bytes.contains(bytes));
    EXPECT_FALSE(bytes.contains(padded));
    bytes.width--;
    EXPECT_FALSE(bytes.covers(padded));
    // Each row goes into the next one
    const SurfaceDesc long_rows{ 0x1000, 65, 64, 64, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(long_rows.covers(long_rows));

    // Every byte belongs to a pixel, whatever the other layout is
    SurfaceDesc tiled = wide;
    tiled.layout = layout::Type::Tiled;
    EXPECT_TRUE(wide.covers(tiled));
    EXPECT_TRUE(tiled.covers(wide));

    // The last row of tiles is not full, though both end at the same address
    SurfaceDesc short_tiled = tiled;
    short_tiled.height = 40;
    EXPECT_EQ(short_tiled.end(), tiled.end());
    EXPECT_FALSE(short_tiled.covers(tiled));

    // Neither are the last tiles of each row
    SurfaceDesc tile_row = tiled;
    tile_row.height = 32;
    SurfaceDesc narrow_tiled = tile_row;
    narrow_tiled.width = narrow_tiled.stride = 40;
    EXPECT_EQ(narrow_tiled.end(), tile_row.end());
    EXPECT_FALSE(narrow_tiled.covers(tile_row));

    // Each row of tiles starts a whole number of tiles after the last one, here one, and has two
    narrow_tiled.height = 64;
    EXPECT_EQ(narrow_tiled.end(), 0x1000 + 3 * 32 * 32 * 4);

    SurfaceDesc moved = wide;
    moved.address += 4;
    EXPECT_FALSE(moved.covers(wide));
}

TEST(color_store, overlaps_pixels_of_another_surface) {
    const SurfaceDesc left{ 0x10000, 64, 64, 128, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(left.overlaps(left));

    // Side by side in the same rows
    SurfaceDesc right = left;
    right.address += 64 * 4;
    EXPECT_FALSE(left.overlaps(right));
    EXPECT_FALSE(right.overlaps(left));

    // One pixel wider, so its rows end in the next ones of the left surface
    SurfaceDesc wide = right;
    wide.width = 65;
    EXPECT_TRUE(left.overlaps(wide));
    EXPECT_TRUE(wide.overlaps(left));
    // Unless there is no next row
    wide.address += 63 * 128 * 4;
    wide.height = 1;
    EXPECT_FALSE(left.overlaps(wide));

    SurfaceDesc below = left;
    below.address = left.end();
    EXPECT_FALSE(left.overlaps(below));
    below.address -= 128 * 4;
    EXPECT_TRUE(left.overlaps(below));

    // The rows of another format can have the same distance
    SurfaceDesc right_16 = right;
    right_16.format = SCE_GXM_COLOR_FORMAT_R5G6B5;
    right_16.stride = 256;
    right_16.width = 128;
    EXPECT_FALSE(left.overlaps(right_16));
    right_16.stride = 192;
    EXPECT_TRUE(left.overlaps(right_16));

    // Tiles side by side
    SurfaceDesc tiled = left;
    tiled.layout = layout::Type::Tiled;
    SurfaceDesc tiled_right = tiled;
    tiled_right.address += 2 * 32 * 32 * 4;
    EXPECT_FALSE(tiled.overlaps(tiled_right));
    tiled_right.address -= 32 * 32 * 4;
    EXPECT_TRUE(tiled.overlaps(tiled_right));

    // The first 32x32 pixels of a swizzled surface are the first quarter of its memory
    SurfaceDesc swizzled = left;
    swizzled.stride = 64;
    swizzled.layout = layout::Type::Swizzled;
    SurfaceDesc second_quarter{ 0x10000 + 32 * 32 * 4, 32, 32, 32, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(swizzled.overlaps(second_quarter));
    swizzled.drawn_width = swizzled.drawn_height = 32;
    EXPECT_FALSE(swizzled.overlaps(second_quarter));
    EXPECT_FALSE(second_quarter.overlaps(swizzled));
    second_quarter.address -= 4;
    EXPECT_TRUE(swizzled.overlaps(second_quarter));
}

TEST(color_store, contains_the_pixels_of_a_texture) {
    const SurfaceDesc surface{ 0x10000, 64, 64, 128, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_TRUE(surface.contains(surface));

    SurfaceDesc part = surface;
    part.address += (16 * 128 + 32) * 4;
    part.width = 32;
    part.height = 48;
    EXPECT_TRUE(surface.contains(part));
    EXPECT_FALSE(part.contains(surface));

    SurfaceDesc past_right = part;
    past_right.width = 33;
    EXPECT_FALSE(surface.contains(past_right));
    SurfaceDesc past_bottom = part;
    past_bottom.height = 49;
    EXPECT_FALSE(surface.contains(past_bottom));

    SurfaceDesc other_stride = part;
    other_stride.stride = 64;
    EXPECT_FALSE(surface.contains(other_stride));
    // Its row is longer than the stride
    SurfaceDesc full_rows = surface;
    full_rows.width = 128;
    SurfaceDesc last_row = full_rows;
    last_row.address += 63 * 128 * 4;
    last_row.height = 1;
    EXPECT_TRUE(full_rows.contains(last_row));
    last_row.width = 256;
    EXPECT_FALSE(full_rows.contains(last_row));
    SurfaceDesc other_layout = surface;
    other_layout.layout = layout::Type::Tiled;
    EXPECT_FALSE(surface.contains(other_layout));

    // The second half of each pixel, up to the last one of the row
    SurfaceDesc second_half = surface;
    second_half.address += 2;
    second_half.stride = 256;
    second_half.width = 127;
    second_half.format = SCE_GXM_COLOR_FORMAT_U16_R;
    EXPECT_TRUE(surface.contains(second_half));
    // Its pixels have the second half of one pixel and the first half of the next one
    SurfaceDesc between = surface;
    between.address += 4;
    between.width = 16;
    between.stride = 64;
    between.format = SCE_GXM_COLOR_FORMAT_F32F32_GR;
    EXPECT_FALSE(surface.contains(between));
    between.address += 4;
    EXPECT_TRUE(surface.contains(between));
    // The last one ends after the row
    SurfaceDesc odd = surface;
    odd.width = 63;
    between.address = surface.address;
    between.width = 32;
    EXPECT_TRUE(surface.contains(between));
    EXPECT_FALSE(odd.contains(between));
    // Smaller pixels can be past the end of the row
    SurfaceDesc past_end = surface;
    past_end.address += 64 * 4 - 2;
    past_end.stride = 512;
    past_end.width = 2;
    past_end.format = SCE_GXM_COLOR_FORMAT_U8_R;
    EXPECT_TRUE(surface.contains(past_end));
    past_end.width = 3;
    EXPECT_FALSE(surface.contains(past_end));

    // The rows of a tile are shorter with smaller pixels, so its pixels are at other places
    SurfaceDesc tiled = surface;
    tiled.layout = layout::Type::Tiled;
    SurfaceDesc tiled_16 = tiled;
    tiled_16.width *= 2;
    tiled_16.stride *= 2;
    tiled_16.format = SCE_GXM_COLOR_FORMAT_U16_R;
    EXPECT_FALSE(tiled.contains(tiled_16));

    // The last tiles are not all in the surface
    SurfaceDesc part_of_tiles = tiled;
    part_of_tiles.height = 40;
    EXPECT_FALSE(part_of_tiles.contains(tiled));
    EXPECT_TRUE(tiled.contains(part_of_tiles));
    EXPECT_TRUE(part_of_tiles.contains(part_of_tiles));
    SurfaceDesc second_row = tiled;
    second_row.address += 32 * 128 * 4;
    second_row.height = 8;
    EXPECT_TRUE(part_of_tiles.contains(second_row));
    second_row.height = 9;
    EXPECT_FALSE(part_of_tiles.contains(second_row));
}

TEST(color_store, common_size_of_two_surfaces) {
    using Size = std::pair<uint32_t, uint32_t>;
    const SurfaceDesc surface{ 0x10000, 64, 64, 128, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    SurfaceDesc other = surface;
    other.width = 96;
    other.height = 32;
    EXPECT_EQ(surface.get_common_size(other), Size(64, 32));
    EXPECT_EQ(other.get_common_size(surface), Size(64, 32));
    other.stride = 96;
    EXPECT_EQ(surface.get_common_size(other), Size(0, 0));
    other.stride = 128;
    other.format = SCE_GXM_COLOR_FORMAT_U16_R;
    EXPECT_EQ(surface.get_common_size(other), Size(0, 0));
    other.format = surface.format;
    other.layout = layout::Type::Tiled;
    EXPECT_EQ(surface.get_common_size(other), Size(0, 0));
    other.layout = surface.layout;
    other.address += 4;
    EXPECT_EQ(surface.get_common_size(other), Size(0, 0));

    // Every pair of swizzled surfaces with sides of 8 to 64 pixels
    const auto describe = [](uint32_t width, uint32_t height) {
        return SurfaceDesc{ 0x10000, width, height, width, layout::Type::Swizzled, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    };
    for (uint32_t sizes = 0; sizes < 256; sizes++) {
        const SurfaceDesc first = describe(8 << (sizes & 3), 8 << (sizes >> 2 & 3));
        const SurfaceDesc second = describe(8 << (sizes >> 4 & 3), 8 << (sizes >> 6));
        const auto is_same_place = [&](uint32_t x, uint32_t y) {
            return layout::swizzled_index(x, y, first.width, first.height) == layout::swizzled_index(x, y, second.width, second.height);
        };
        const auto [width, height] = first.get_common_size(second);
        ASSERT_TRUE(width <= first.width && width <= second.width && height <= first.height && height <= second.height);
        EXPECT_EQ(first.contains(second), width == second.width && height == second.height);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++)
                ASSERT_TRUE(is_same_place(x, y));
        }
        // The pixels after them are at other places
        EXPECT_FALSE(width < std::min(first.width, second.width) && is_same_place(width, 0));
        EXPECT_FALSE(height < std::min(first.height, second.height) && is_same_place(0, height));
    }
    // The first square of a row or a column, and smaller ones in it
    EXPECT_EQ(describe(64, 128).get_common_size(describe(64, 64)), Size(64, 64));
    EXPECT_EQ(describe(128, 64).get_common_size(describe(64, 64)), Size(64, 64));
    EXPECT_EQ(describe(128, 64).get_common_size(describe(64, 128)), Size(64, 64));
    EXPECT_EQ(describe(64, 128).get_common_size(describe(64, 256)), Size(64, 128));
    EXPECT_EQ(describe(64, 64).get_common_size(describe(32, 32)), Size(32, 32));
    EXPECT_EQ(describe(64, 64).get_common_size(describe(64, 32)), Size(32, 32));
    EXPECT_EQ(describe(64, 64).get_common_size(describe(32, 64)), Size(32, 64));
    EXPECT_EQ(describe(128, 64).get_common_size(describe(32, 128)), Size(32, 64));
}

TEST(color_store, finds_the_start_of_a_texture) {
    using Start = std::optional<std::pair<uint32_t, uint32_t>>;
    const SurfaceDesc surface{ 0x10000, 64, 64, 128, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    SurfaceDesc part = surface;
    part.address += (16 * 128 + 32) * 4;
    EXPECT_EQ(surface.find_start(part), Start({ 32, 16 }));
    EXPECT_EQ(part.find_start(surface), std::nullopt);
    // The rest of longer rows is in the next rows
    part.width = 96;
    EXPECT_EQ(surface.find_start(part), Start({ 32, 16 }));
    part.width = 97;
    EXPECT_EQ(surface.find_start(part), std::nullopt);
    part.width = 64;
    part.stride = 64;
    EXPECT_EQ(surface.find_start(part), std::nullopt);
    part.stride = 128;
    part.layout = layout::Type::Tiled;
    EXPECT_EQ(surface.find_start(part), std::nullopt);

    // Uncharted has normals in the second half of each pixel, and reads them as every other texel of a texture
    const SurfaceDesc halves{ 0x10000, 720, 408, 720, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_F32F32_GR };
    SurfaceDesc normals{ 0x10004, 1440, 408, 1440, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_EQ(halves.find_start(normals), Start({ 1, 0 }));
    normals.address += (3 * 720 + 10) * 8;
    EXPECT_EQ(halves.find_start(normals), std::nullopt);
    normals.width -= 20;
    EXPECT_EQ(halves.find_start(normals), Start({ 21, 3 }));
    // Larger pixels start at a multiple of their size
    SurfaceDesc pairs{ 0x10008, 32, 64, 64, layout::Type::Linear, SCE_GXM_COLOR_FORMAT_F32F32_GR };
    EXPECT_EQ(surface.find_start(pairs), Start({ 1, 0 }));
    pairs.address -= 4;
    EXPECT_EQ(surface.find_start(pairs), std::nullopt);

    // The third tile of the second row of tiles, and a pixel in it
    SurfaceDesc tiled = surface;
    tiled.layout = layout::Type::Tiled;
    SurfaceDesc tile = tiled;
    tile.address += (4 + 2) * 32 * 32 * 4;
    EXPECT_EQ(tiled.find_start(tile), Start({ 64, 32 }));
    tile.address += 4;
    EXPECT_EQ(tiled.find_start(tile), std::nullopt);
    // Smaller pixels are at other places in a tile
    SurfaceDesc tiled_16 = tiled;
    tiled_16.stride *= 2;
    tiled_16.format = SCE_GXM_COLOR_FORMAT_U16_R;
    EXPECT_EQ(tiled.find_start(tiled_16), std::nullopt);

    // The second square of a tall swizzled surface
    const SurfaceDesc swizzled{ 0x10000, 64, 128, 64, layout::Type::Swizzled, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    SurfaceDesc square = swizzled;
    square.height = 64;
    EXPECT_EQ(swizzled.find_start(square), Start({ 0, 0 }));
    square.address += 64 * 64 * 4;
    EXPECT_EQ(swizzled.find_start(square), Start({ 0, 64 }));
    square.address -= 32 * 32 * 4;
    EXPECT_EQ(swizzled.find_start(square), std::nullopt);
    // A larger stride doesn't put the second square to the right of the first one
    SceGxmColorSurface strided{};
    strided.width = 64;
    strided.height = 128;
    strided.strideInPixels = 128;
    strided.data = Ptr<void>(0x10000);
    strided.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
    strided.surfaceType = SCE_GXM_COLOR_SURFACE_SWIZZLED;
    EXPECT_EQ(describe_color_surface(strided), swizzled);
    const SurfaceDesc beside{ 0x10000, 128, 64, 128, layout::Type::Swizzled, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_EQ(swizzled.find_start(beside), std::nullopt);
    // The squares are smaller in a wide one, so other pixels come after the first ones
    SurfaceDesc wide = swizzled;
    wide.height = 32;
    EXPECT_EQ(wide.find_start(wide), Start({ 0, 0 }));
    EXPECT_EQ(wide.find_start(swizzled), std::nullopt);
}

TEST(color_store, moves_swizzled_pixels_with_the_size) {
    const SurfaceDesc square{ 0x10000, 128, 128, 128, layout::Type::Swizzled, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    SurfaceDesc wide = square;
    wide.height = 64;
    SurfaceDesc tall = square;
    tall.height = 256;
    EXPECT_FALSE(square.has_places_of(wide));
    EXPECT_FALSE(wide.has_places_of(square));
    // The first square of a tall surface has the pixels of a surface with only that one
    EXPECT_TRUE(tall.has_places_of(square));
    EXPECT_FALSE(square.has_places_of(tall));

    for (const layout::Type type : { layout::Type::Linear, layout::Type::Tiled }) {
        SurfaceDesc large = square;
        large.layout = type;
        SurfaceDesc small = wide;
        small.layout = type;
        EXPECT_TRUE(large.has_places_of(small));
        EXPECT_FALSE(small.has_places_of(large));
        EXPECT_FALSE(large.has_places_of(square));
        small.format = SCE_GXM_COLOR_FORMAT_A8R8G8B8;
        EXPECT_TRUE(large.has_places_of(small));
        EXPECT_FALSE(large.has_pixels_of(small));
        small.stride *= 2;
        EXPECT_FALSE(large.has_places_of(small));
    }
}

// A scene on the first rows of an image leaves the others in it, so writes to their memory count too
TEST(color_store, widens_a_surface_to_its_image) {
    MemState mem;
    ASSERT_TRUE(init(mem, false));
    const Address memory = alloc(mem, 128 * 256 * 4, "surface");
    for (const layout::Type type : { layout::Type::Linear, layout::Type::Tiled, layout::Type::Swizzled }) {
        const SurfaceDesc part{ memory, 128, 128, 128, type, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
        SurfaceDesc image = part;
        image.height = 256;
        EXPECT_EQ(part.widened(mem, 128, 256), image);
        EXPECT_EQ(part.widened(mem, 128, 512), part);
    }
    // Its squares are smaller than those of the image
    const SurfaceDesc low{ memory, 128, 64, 128, layout::Type::Swizzled, SCE_GXM_COLOR_FORMAT_A8B8G8R8 };
    EXPECT_EQ(low.widened(mem, 128, 256), low);
    deinit_mem(mem);
}

namespace {

SurfaceDesc linear_samples(SceGxmDepthStencilFormat samples, uint32_t width, uint32_t height, uint32_t stride) {
    SceGxmDepthStencilSurface surface{};
    surface.set_type(SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR);
    surface.set_format(samples);
    surface.set_stride(stride);
    surface.depth_data = Ptr<void>(samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 ? 0 : 0x1000);
    surface.stencil_data = Ptr<void>(0x9000);
    return samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 ? *describe_stencil(surface, width, height) : *describe_depth(surface, width, height);
}

// Stores one depth and stencil value and returns the guest sample
uint32_t store_sample(SceGxmDepthStencilFormat samples, float depth, uint8_t stencil, bool mask = false) {
    SurfaceDesc surface = linear_samples(samples, 1, 1, 32);
    surface.mask = mask;
    std::array<uint8_t, 8> host{};
    if (surface.has_depth())
        std::memcpy(host.data(), &depth, sizeof(depth));
    if (surface.has_stencil())
        host[host_stencil_offset(surface)] = stencil;
    uint32_t sample = 0;
    store_depth_stencil(surface, reinterpret_cast<uint8_t *>(&sample), host.data());
    return sample;
}

} // namespace

// The expected values are the output of the render_depth_encode and render_depth_encode_d16 hardware tests
TEST(depth_store, rounds_down) {
    // A depth of n / 2^16 is stored as n, and so is anything below the next one
    for (uint32_t value = 0; value < 0x10000; value++) {
        const float depth = std::ldexp(static_cast<float>(value), -16);
        ASSERT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, depth, 0), value);
        ASSERT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, std::nextafter(std::ldexp(static_cast<float>(value + 1), -16), 0.0f), 0), value);
        ASSERT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, depth, 0x42), 0x42000000 | (value << 8));
    }
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, 1.0f, 0), 0xFFFFu);
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, 1.0f, 0xFF), 0xFFFFFFFFu);
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, std::nextafter(1.0f, 0.0f), 0), 0xFFFFFFu);
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, std::ldexp(1.0f, -24), 1), 0x01000001u);
}

TEST(depth_store, float_depth_is_stored_as_it_is) {
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, 0.25f, 0), 0x3E800000u);
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, 0.25f, 0, false), 0x3E800000u);
    EXPECT_EQ(store_sample(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, 0.25f, 0, true), 0xBE800000u);
}

// Loading samples and storing them again gives the same memory
TEST(depth_store, load_and_store_keep_the_samples) {
    constexpr uint32_t width = 256;
    constexpr uint32_t height = 256;
    const auto round_trip = [](SceGxmDepthStencilFormat samples, layout::Type type, const auto &guest) {
        SurfaceDesc surface = linear_samples(samples, width, height, width);
        surface.layout = type;
        std::vector<uint8_t> host(host_samples_size(surface));
        load_depth_stencil(surface, reinterpret_cast<const uint8_t *>(guest.data()), host.data());
        auto stored = guest;
        std::ranges::fill(stored, 0);
        store_depth_stencil(surface, reinterpret_cast<uint8_t *>(stored.data()), host.data());
        EXPECT_EQ(stored, guest) << std::hex << samples;
        return host;
    };
    for (const layout::Type type : { layout::Type::Linear, layout::Type::Tiled }) {
        std::vector<uint16_t> words(width * height);
        std::vector<uint32_t> samples(width * height);
        std::vector<uint8_t> bytes(width * height);
        for (uint32_t i = 0; i < width * height; i++) {
            words[i] = static_cast<uint16_t>(i);
            // Both ends of the range, and all stencil values
            samples[i] = (i << 24) | (i & 1 ? 0xFFFFFF - i : i);
            bytes[i] = static_cast<uint8_t>(i * 7);
        }
        round_trip(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, type, words);
        round_trip(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, type, samples);
        round_trip(SCE_GXM_DEPTH_STENCIL_FORMAT_S8, type, bytes);
        for (uint32_t i = 0; i < width * height; i++)
            samples[i] = i << 14;
        round_trip(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, type, samples);
        round_trip(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, type, samples);
    }
}

// The expected values are the output of the render_depth_encode_d16 hardware test
TEST(depth_store, the_largest_value_is_loaded_as_one) {
    const auto load = [](SceGxmDepthStencilFormat samples, uint32_t guest) {
        const SurfaceDesc surface = linear_samples(samples, 1, 1, 32);
        std::vector<uint8_t> memory(32 * 4);
        std::memcpy(memory.data(), &guest, sizeof(guest));
        std::vector<uint8_t> host(host_samples_size(surface));
        load_depth_stencil(surface, memory.data(), host.data());
        float depth;
        std::memcpy(&depth, host.data(), sizeof(depth));
        return depth;
    };
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, 0xFFFF), 1.0f);
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, 0xFFFE), std::ldexp(65534.0f, -16));
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_D16, 0x8000), 0.5f);
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, 0x42FFFFFF), 1.0f);
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, 0x42800000), 0.5f);
    // The mask is in the sign
    EXPECT_EQ(load(SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, 0xBE800000), 0.25f);
}

// Only the samples of the surface are written, each at its place
TEST(depth_store, leaves_the_memory_around_the_samples) {
    constexpr uint32_t width = 33;
    constexpr uint32_t height = 40;
    constexpr uint32_t stride = 64;
    for (const layout::Type type : { layout::Type::Linear, layout::Type::Tiled }) {
        for (const SceGxmDepthStencilFormat samples : { SCE_GXM_DEPTH_STENCIL_FORMAT_S8, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_FORMAT_D16 }) {
            SurfaceDesc surface = linear_samples(samples, width, height, stride);
            surface.layout = type;
            std::vector<uint8_t> host(host_samples_size(surface));
            const uint32_t bytes = samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 ? 1 : samples == SCE_GXM_DEPTH_STENCIL_FORMAT_D16 ? 2
                                                                                                                                : 4;
            std::vector<uint8_t> guest(stride * 64 * bytes, SENTINEL);
            std::vector<uint8_t> expected = guest;
            for (uint32_t y = 0; y < height; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    const uint32_t depth_bits = y * width + x;
                    const uint8_t stencil = static_cast<uint8_t>(y * 5 + x);
                    const float depth = std::ldexp(static_cast<float>(depth_bits), samples == SCE_GXM_DEPTH_STENCIL_FORMAT_D16 ? -16 : -24);
                    if (surface.has_depth())
                        std::memcpy(host.data() + (y * width + x) * sizeof(depth), &depth, sizeof(depth));
                    if (surface.has_stencil())
                        host[host_stencil_offset(surface) + y * host_stencil_row_bytes(surface) + x] = stencil;
                    const uint32_t sample = samples == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 ? stencil
                        : samples == SCE_GXM_DEPTH_STENCIL_FORMAT_D16                  ? depth_bits
                                                                                       : (static_cast<uint32_t>(stencil) << 24) | depth_bits;
                    const uint32_t index = type == layout::Type::Linear ? y * stride + x : layout::tiled_index(x, y, stride);
                    std::memcpy(expected.data() + index * bytes, &sample, bytes);
                }
            }
            store_depth_stencil(surface, guest.data(), host.data());
            EXPECT_EQ(guest, expected) << std::hex << samples;
        }
    }
}

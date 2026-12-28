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
#include <mem/ptr.h>
#include <renderer/completion.h>
#include <renderer/gxm_types.h>
#include <util/containers.h>
#include <vkutil/objects.h>

#include <optional>
#include <set>

namespace renderer {
struct TextureSource;
}

namespace renderer::vulkan {

struct VKRenderTarget;
struct VKState;
struct Viewport;

// used for in-shader texture viewport
struct TextureViewport {
    std::pair<float, float> ratio = { 1.0f, 1.0f };
    std::pair<float, float> offset = { 0.0f, 0.0f };
};

enum struct SurfaceTiling {
    Linear,
    Swizzled,
    Tiled
};

struct SurfaceCacheInfo {
    vkutil::Image texture;
    SurfaceTiling tiling;
    // for d32s8 surfaces, this is the size of the depth part
    uint32_t total_bytes;
};

struct Framebuffer {
    // standard framebuffer, used most of the time
    vk::Framebuffer standard;
    // framebuffer used with shader interlock
    vk::Framebuffer shader_interlock;
    // base color image used by the framebuffer
    vkutil::Image *base_image;
    vk::Extent2D extent;
};

struct CastedTexture {
    vkutil::Image texture;
    // only used if an image to image copy is not possible
    vkutil::Buffer transition_buffer;
    uint64_t scene_timestamp = 0;
    uint32_t cropped_x = 0;
    uint32_t cropped_y = 0;
    uint32_t cropped_width = 0;
    uint32_t cropped_height = 0;
    SceGxmColorBaseFormat format;
    vk::ComponentMapping swizzle;
    uint32_t mip_levels = 1;
    vk::ImageView mip_view = nullptr;
    // the texture holds the surface content as of the last copy, except for the dirty rectangle (surface coordinates)
    bool valid = false;
    int32_t dirty_x0 = 0;
    int32_t dirty_y0 = 0;
    int32_t dirty_x1 = 0;
    int32_t dirty_y1 = 0;
};

struct ColorSurfaceCacheInfo : public SurfaceCacheInfo {
    uint16_t width;
    uint16_t height;
    uint16_t original_width;
    uint16_t original_height;
    uint32_t stride_bytes;
    uint64_t last_frame_rendered;

    SceGxmColorBaseFormat format;
    vk::ComponentMapping swizzle;
    // The format with the component order of the last scene
    SceGxmColorFormat guest_format;

    Ptr<void> data;
    std::vector<CastedTexture> casted_textures;
    // use a unique_ptr for the following objects as they may not be used

    // same image with a different format or swizzle, one view for each of them
    struct AlternateView {
        vk::ImageView view;
        vk::Format format;
        vk::ComponentMapping mapping;
        uint32_t levels;
        bool sampled_only;
    };
    std::vector<AlternateView> alternate_views;

    // sRGB attachment view of the UNORM image used for interlock storage access
    vk::ImageView gamma_view = nullptr;
    // upscaled surfaces are sampled through all their mip levels to keep the Vita filtering footprint
    uint32_t mip_levels = 1;
    vk::ImageView mip_view = nullptr;
    uint64_t written_scene = 0;
    uint64_t mipmap_scene = 0;

    // only used when upscaling is enabled, to downscale the image first
    std::unique_ptr<vkutil::Image> blit_image;
};

// The depth or the stencil of an image, with the component order of a texture
struct DepthStencilView {
    vk::ImageView view;
    vk::ImageAspectFlags aspect;
    vk::ComponentMapping mapping;
};

struct DepthSurfaceView {
    vkutil::Image image;
    std::vector<DepthStencilView> views;
    // used so that we copy the depth stencil at most once per scene
    uint64_t scene_timestamp;
    uint32_t delta_col;
    uint32_t delta_row;
};

struct DepthStencilSurfaceCacheInfo : public SurfaceCacheInfo {
    SceGxmDepthStencilSurface surface;
    // stride in samples
    uint32_t stride_samples;

    // used when reading from this depth stencil in a shader with texture viewport enabled
    std::vector<DepthStencilView> views;

    // used when texture viewport is not enabled
    std::vector<DepthSurfaceView> read_surfaces;

    // only used when upscaling is enabled, to scale the image before a store and after a load
    std::unique_ptr<vkutil::Image> blit_image;
};

// result when looking in the surface cache for a texture
struct TextureLookupResult {
    vk::ImageView view;
    vkutil::ImageLayout layout;
    vk::Format format;
    bool has_mipmaps = false;
};

// result when trying to retrieve a surface from the surface cache
struct SurfaceRetrieveResult {
    vk::ImageView view;
    vkutil::Image *base_image;
};

class VKSurfaceCache {
private:
    VKState &state;

    // only have 64 color surfaces and 64 depth surfaces allocated at most at a given time
    static constexpr uint32_t max_surfaces_allowed = 64;

    std::map<Address, ColorSurfaceCacheInfo *> color_address_lookup;

    std::map<Address, DepthStencilSurfaceCacheInfo *> depth_address_lookup;
    std::map<Address, DepthStencilSurfaceCacheInfo *> stencil_address_lookup;

    // structure allowing to set the lru surface with a good complexity
    lru::Queue<ColorSurfaceCacheInfo> color_surface_queue;
    lru::Queue<DepthStencilSurfaceCacheInfo> ds_surface_queue;

    std::map<std::pair<vk::ImageView, vk::ImageView>, Framebuffer> framebuffer_array;

    VKRenderTarget *target = nullptr;
    ColorSurfaceCacheInfo *last_written_surface = nullptr;
    // color surface the current scene renders to
    ColorSurfaceCacheInfo *rendered_surface = nullptr;

    // addresses of the color surfaces drawn with shader interlock, which need the storage usage
    std::set<Address> storage_surfaces;

    // area drawn by the scene since the last flush_scene_writes (surface coordinates)
    int32_t written_x0 = INT32_MAX;
    int32_t written_y0 = INT32_MAX;
    int32_t written_x1 = 0;
    int32_t written_y1 = 0;

    // destroy all framebuffers using view as their color or depth-stencil
    void destroy_framebuffers(vk::ImageView view);

    // The image of guest size that an upscaled surface is copied through, ready to be written to
    vkutil::Image &prepare_blit_image(vk::CommandBuffer cmd_buffer, ColorSurfaceCacheInfo &info);
    void set_stencil_address(MemState &mem, DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data);
    std::unique_ptr<ReadbackBuffer> take_readback_buffer(size_t size);
    // The image with the depth or stencil samples of the surface, null if there is none
    DepthStencilSurfaceCacheInfo *find_samples(const SurfaceDesc &surface) const;
    // The image of guest size that upscaled samples are copied through, ready to be written to
    vkutil::Image &prepare_samples_blit_image(vk::CommandBuffer cmd_buffer, DepthStencilSurfaceCacheInfo &info);
    // Copies the surface from guest memory to its image, before the draws of the scene. False if it can't.
    bool load_color_surface(MemState &mem, ColorSurfaceCacheInfo &info, const SurfaceDesc &surface);
    void init_color_surface_image(vkutil::Image &image, bool storage, uint32_t mip_levels);

    void destroy_casted_textures(ColorSurfaceCacheInfo &info);
    void destroy_surface(ColorSurfaceCacheInfo &info);
    void destroy_surface(DepthStencilSurfaceCacheInfo &info);

    std::map<vk::Format, bool> mipmappable_formats;
    uint32_t get_surface_mip_levels(vk::Format format, uint32_t width, uint32_t height);
    void generate_mipmaps(vkutil::Image &image, uint32_t mip_levels);
    vk::ImageView retrieve_depth_stencil_view(vk::Image image, std::vector<DepthStencilView> &views, vk::ImageAspectFlags aspect, vk::ComponentMapping mapping);
    vk::ImageView retrieve_alternate_view(ColorSurfaceCacheInfo &info, vk::Format format, vk::ComponentMapping mapping, uint32_t levels, bool sampled_only);

public:
    // a draw of the current scene may write anywhere in this area of its color surface
    void note_draw_scissor(const vk::Rect2D &scissor) {
        written_x0 = std::min(written_x0, scissor.offset.x);
        written_y0 = std::min(written_y0, scissor.offset.y);
        written_x1 = std::max(written_x1, scissor.offset.x + static_cast<int32_t>(scissor.extent.width));
        written_y1 = std::max(written_y1, scissor.offset.y + static_cast<int32_t>(scissor.extent.height));
    }
    // the draws noted so far changed the color surface, the copies made of it must be updated
    void flush_scene_writes();

    // Color surfaces are created without the storage usage as it prevents some GPUs from compressing them.
    // Replace the color surface of the current scene by a copy with it, outside of a render pass.
    // Returns whether the surface changed, the framebuffers of the scene must then be retrieved again.
    bool add_storage_to_rendered_surface();

    // when creating a mutable image, can we pass as an argument
    // the possible format used for an image view to improve performance ?
    bool support_image_format_specifier = false;

    explicit VKSurfaceCache(VKState &state);
    void cleanup();

    SurfaceRetrieveResult retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color);
    std::optional<TextureLookupResult> retrieve_color_surface_as_texture(Address surface, const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only);

    SurfaceRetrieveResult retrieve_depth_stencil_for_framebuffer(MemState &mem, SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height);
    std::optional<TextureLookupResult> retrieve_depth_stencil_as_texture(const TextureSource &source, const SceGxmTexture &texture, TextureViewport *texture_viewport);

    Framebuffer &retrieve_framebuffer_handle(MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        vk::RenderPass standard_render_pass, vk::RenderPass interlock_render_pass, vk::ImageView &color_view, vk::ImageView &ds_view);

    // The store of the last pixels drawn to the surface, nothing if it isn't cached or its format can't be stored
    std::optional<SurfaceStore> prepare_color_store(const SurfaceDesc &surface);
    // Records the copy of the image for the store, after the draws
    void start_color_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store);
    // The same for the depth or stencil samples of the last scene that drew to them
    std::optional<SurfaceStore> prepare_samples_store(const SurfaceDesc &surface);
    void start_samples_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store);
    // Copies depth and stencil samples from guest memory to the image of surface, before the draws of the scene. The ones
    // that loaded doesn't have become the background values.
    void load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface);

    // destroy all framebuffers associated with render_target
    // (meaning their color or depth-stencil surface is not backed by memory)
    void destroy_associated_framebuffers(const VKRenderTarget *render_target);

    // Return the image along with the viewport to be displayed on the screen
    // Viewport should already have its fields width and height filled
    vk::ImageView sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t pitch, Viewport &viewport);

    // Dump an rgba8 frame with the given properties to the returned vector
    // if this function fails, the vector will be empty
    std::vector<uint32_t> dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch);

    void set_render_target(VKRenderTarget *new_target) {
        target = new_target;
    }
};
} // namespace renderer::vulkan

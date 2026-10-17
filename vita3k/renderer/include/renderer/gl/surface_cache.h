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

#include <glutil/object_array.h>
#include <gxm/types.h>
#include <mem/ptr.h>
#include <renderer/color_store.h>
#include <renderer/gxm_types.h>

#include <array>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <glad/glad.h>

struct MemState;

namespace renderer {
struct State;
struct TextureSource;

namespace gl {

struct GLRenderTarget;

struct GLSurfaceCacheInfo {
    enum {
        FLAG_FREE = 1 << 0
    };

    std::uint32_t flags = FLAG_FREE;
};

struct GLCastedTexture {
    GLObjectArray<1> texture;
    std::uint64_t last_used_time = 0; // Use for garbage collect on the next frame
    std::uint32_t cropped_x = 0;
    std::uint32_t cropped_y = 0;
    std::uint32_t cropped_width = 0;
    std::uint32_t cropped_height = 0;
    SceGxmColorBaseFormat format;
    bool srgb = false;
    // The surface has other pixels than this copy of them
    bool is_dirty = true;
};

struct GLColorSurfaceCacheInfo {
    // The pixels in guest memory that the texture has, with the component order of the last scene
    SurfaceDesc surface{};
    std::uint16_t width;
    std::uint16_t height;

    bool is_ping_pong_dirty = true;
    // written with gamma correction, stored as sRGB
    bool srgb = false;
    bool is_ping_pong_mipmapped = false;
    bool is_mipmap_dirty = true;
    // sRGB decode mode the mips were generated with
    bool mipmap_decode = true;
    GLObjectArray<1> gl_texture;
    GLObjectArray<1> gl_float_view;
    // sRGB view of the RGBA8 storage, attached and sampled when gamma corrected
    GLObjectArray<1> gl_srgb_view;
    GLObjectArray<1> gl_ping_pong_texture;
    // what the surface had at the start of the scene, read in its place while it is rendered to
    GLObjectArray<1> scene_start_texture;

    std::vector<std::unique_ptr<GLCastedTexture>> casted_textures;

    // A scene or a transfer changes the texture
    void mark_changed() {
        is_ping_pong_dirty = true;
        is_mipmap_dirty = true;
        for (const auto &casted : casted_textures)
            casted->is_dirty = true;
    }

    // The format of the texture, which can have more components than the surface
    SceGxmColorBaseFormat image_format() const {
        return get_image_format(surface.format);
    }
};

// GL_NV_depth_buffer_float format; unlike the ARB format, it retains unnormalized depth.
inline constexpr GLenum UNCLAMPED_DEPTH_STENCIL_FORMAT = 0x8DAC; // GL_DEPTH32F_STENCIL8_NV

struct GLDepthStencilSurfaceCacheInfo : public GLSurfaceCacheInfo {
    SceGxmDepthStencilSurface surface;
    // Depth is a 32 bit float on the GPU, whatever its format in guest memory is
    GLenum internal_format = GL_DEPTH32F_STENCIL8;
    GLObjectArray<1> gl_texture;
    std::int32_t width;
    std::int32_t height;
    // The size without the resolution multiplier
    std::int32_t guest_width;
    std::int32_t guest_height;
};

void generate_surface_mipmaps(GLuint texture, float res_multiplier);

class GLProcessSurfaceCache {
private:
    static constexpr std::uint32_t MAX_CACHE_SIZE_PER_CONTAINER = 64;

    std::map<std::uint64_t, std::unique_ptr<GLColorSurfaceCacheInfo>, std::greater<std::uint64_t>> color_surface_textures;
    std::array<GLDepthStencilSurfaceCacheInfo, MAX_CACHE_SIZE_PER_CONTAINER> depth_stencil_textures;
    std::unordered_map<std::uint64_t, GLObjectArray<1>> framebuffer_array;
    std::unordered_map<GLuint, GLuint> raw_to_float_view;
    std::unordered_map<GLuint, GLuint> srgb_views;
    // color storage that has not been initialized yet, cleared by the first framebuffer made with it
    std::unordered_set<GLuint> uncleared_color_textures;

    std::vector<size_t> last_use_color_surface_index;
    std::vector<size_t> last_use_depth_stencil_surface_index;

    GLObjectArray<1> read_framebuffer;
    GLObjectArray<1> typeless_copy_buffer;
    std::size_t typeless_copy_buffer_size = 0;

    GLObjectArray<1> srgb_flush_pbo;
    std::size_t srgb_flush_pbo_size = 0;
    std::unordered_set<GLuint> pending_srgb_flush;

    struct DepthCopy {
        GLObjectArray<1> texture;
        GLenum internal_format = 0;
        GLint width = 0;
        GLint height = 0;
    };
    // What the texture units sample instead of a part of a depth surface or a multisampled one, with one texel per sample
    std::array<DepthCopy, 2 * SCE_GXM_MAX_TEXTURE_UNITS> depth_copies;

    // read and draw framebuffers used to scale multisampled depth surfaces
    GLObjectArray<2> depth_scale_framebuffers;

    const GLRenderTarget *target = nullptr;
    std::uint64_t scene_color_address = 0;
    bool scene_written_per_macroblock = false;

    struct SrgbCopy {
        GLObjectArray<1> texture;
        GLint width = 0;
        GLint height = 0;
    };
    // sRGB copies of the surfaces sampled with gamma, by surface texture
    std::unordered_map<GLuint, std::unique_ptr<SrgbCopy>> srgb_copies;

    struct GammaSampling {
        GLuint surface = 0;
        bool on_copy = false;
    };
    // texture units sampling with gamma a surface stored as sRGB, by unit
    std::unordered_map<std::size_t, GammaSampling> gamma_samplings;

private:
    // Reads pixels of the texture of a surface to memory, or to the bound buffer. Returns false if that isn't possible.
    bool read_pixels(GLuint texture, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels);
    // Copies to the bound texture. Returns false if that isn't possible.
    bool do_typeless_copy(const GLuint dest_texture, const GLuint source_texture, const GLenum dest_internal,
        const GLenum dest_upload_format, const GLenum dest_type, const int dest_bpp, const GLenum source_format, const GLenum source_type,
        const int source_bpp, const int dest_x, const int y, const int source_texture_width, const int source_texture_height, const int dest_width, const int height);
    void save_scene_start(GLColorSurfaceCacheInfo &info);
    void release_srgb_copies(const GLColorSurfaceCacheInfo &info);
    void erase_framebuffers_for_color(const GLColorSurfaceCacheInfo &info);
    void set_stencil_address(State &state, MemState &mem, GLDepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data);
    bool can_view_as_srgb(GLenum internal_format) const;
    // Makes the texture of a surface and fills it with zeros
    bool create_color_image(const State &state, GLColorSurfaceCacheInfo &info);
    // Makes this surface the last one to remove
    void use_color_surface(Address address);
    // The texture units that sample the old image of a surface get the new one
    void rebind_color_surface(const GLColorSurfaceCacheInfo &from, const GLColorSurfaceCacheInfo &to, float res_multiplier);
    void remove_color_surface(State &state, MemState &mem, Address address);
    // Makes an image for the surface in place of the one at this address, whose pixels it can keep. Null if it can't.
    GLColorSurfaceCacheInfo *replace_color_surface(const State &state, Address address, std::unique_ptr<GLColorSurfaceCacheInfo> info, bool keeps_pixels);
    // A texture with a part of a surface, which source has the pixels of, as another format
    GLuint copy_color_region(const State &state, GLColorSurfaceCacheInfo &info, GLuint source, SceGxmColorBaseFormat format,
        std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, bool srgb);
    // Above 1x a texture of this format is filtered with its mipmaps
    void prepare_mipmaps(const State &state, GLuint texture, SceGxmColorBaseFormat format, bool srgb);

public:
    bool support_srgb_decode = false;
    bool support_unclamped_depth = false;

    explicit GLProcessSurfaceCache();

    void cleanup();

    // The texture that a scene on this surface draws to
    GLuint retrieve_color_surface(State &state, MemState &mem, const SceGxmColorSurface &surface);
    // The pixels of the color surface at an address for a texture and their component order, 0 if they have to be read from memory
    GLuint retrieve_color_surface_as_texture(State &state, MemState &mem, Address surface, const SceGxmTexture &gxm_texture, SceGxmColorBaseFormat format, std::uint32_t &swizzle);
    GLuint retrieve_ping_pong_color_surface_texture_handle(Ptr<void> address, float mipmap_res_multiplier);
    // created is set when the copy was (re)made and still has the default sampling parameters
    GLuint retrieve_srgb_copy(GLuint texture, bool *created = nullptr);
    // the sRGB view of a surface texture, or 0
    GLuint srgb_view_of(GLuint texture) const;
    // The texture that holds the surface, 0 if there is none
    GLuint find_color_surface(const SurfaceDesc &surface) const;
    // The texture with the depth or stencil samples of the surface, null if there is none
    const GLDepthStencilSurfaceCacheInfo *find_samples(const SurfaceDesc &surface) const;
    void set_color_surface_srgb(Ptr<void> address, bool srgb);
    void flush_srgb_attachment(GLuint texture);
    // the texture unit samples this surface with gamma, or something else when surface is 0
    void set_gamma_sampling(std::size_t unit, GLuint surface);
    // keep the gamma sampling units decoding while their surface is stored as RGBA8
    void refresh_gamma_samplings();

    // We really can't sample this around... The only usage of this function is interally load/store from this texture.
    GLuint retrieve_depth_stencil_texture_handle(State &state, MemState &mem, const SceGxmDepthStencilSurface &surface, std::int32_t guest_width,
        std::int32_t guest_height);
    // The texture with the depth that source says for a texture unit, 0 if there is none
    GLuint retrieve_depth_as_texture(State &state, MemState &mem, std::size_t unit, const TextureSource &source, const SceGxmTexture &texture);
    GLuint retrieve_framebuffer_handle(State &state, MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        GLuint *color_texture_handle = nullptr, GLuint *ds_texture_handle = nullptr);
    GLuint retrieve_float_blend_framebuffer_handle(GLuint color_handle, GLuint ds_handle);

    void set_render_target(const GLRenderTarget *new_target) {
        target = new_target;
    }
    // With macroblock sync, each macroblock is written to memory before the next one is rendered
    void begin_scene(Ptr<void> color_address, bool written_per_macroblock);
    void end_scene();

    GLuint sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t width, uint32_t height, const std::uint32_t pitch, float *uvs, const float res_multiplier, SceFVector2 &texture_size, SceGxmColorFormat &color_format);
    std::vector<uint32_t> dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch, float res_multiplier);
    // Fills the pixels of a surface too, whose address it returns, or 0 if there is none or it can't
    Address transfer_fill(const State &state, const SceGxmTransferImage &dest, std::uint32_t fill_color);
};

class GLSurfaceCache {
    std::unordered_map<const MemState *, std::unique_ptr<GLProcessSurfaceCache>> processes;
    const GLRenderTarget *target = nullptr;

    GLProcessSurfaceCache &for_process(MemState &mem);

public:
    bool support_srgb_decode = false;
    bool support_unclamped_depth = false;

    void cleanup();
    void cleanup_process(MemState &mem);
    void set_render_target(const GLRenderTarget *new_target) { target = new_target; }
    void begin_scene(MemState &mem, Ptr<void> address, bool written_per_macroblock);
    void end_scene(MemState &mem);

    GLuint retrieve_color_surface_as_texture(State &state, MemState &mem, Address surface, const SceGxmTexture &texture,
        SceGxmColorBaseFormat format, std::uint32_t &swizzle);
    GLuint retrieve_depth_stencil_texture_handle(State &state, MemState &mem, const SceGxmDepthStencilSurface &surface,
        std::int32_t width = -1, std::int32_t height = -1);
    GLuint retrieve_depth_as_texture(State &state, MemState &mem, std::size_t unit, const TextureSource &source, const SceGxmTexture &texture);
    GLuint retrieve_framebuffer_handle(State &state, MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        GLuint *color_handle = nullptr, GLuint *ds_handle = nullptr);
    GLuint find_color_surface(MemState &mem, const SurfaceDesc &surface);
    const GLDepthStencilSurfaceCacheInfo *find_samples(MemState &mem, const SurfaceDesc &surface);

    GLuint retrieve_ping_pong_color_surface_texture_handle(MemState &mem, Ptr<void> address, float multiplier);
    GLuint retrieve_srgb_copy(MemState &mem, GLuint texture, bool *created = nullptr);
    GLuint srgb_view_of(MemState &mem, GLuint texture);
    void set_color_surface_srgb(MemState &mem, Ptr<void> address, bool srgb);
    void flush_srgb_attachment(MemState &mem, GLuint texture);
    void set_gamma_sampling(MemState &mem, std::size_t unit, GLuint surface);
    void refresh_gamma_samplings(MemState &mem);
    GLuint retrieve_float_blend_framebuffer_handle(MemState &mem, GLuint color, GLuint depth);

    GLuint sourcing_color_surface_for_presentation(MemState &mem, Ptr<const void> address, uint32_t width, uint32_t height,
        std::uint32_t pitch, float *uvs, float multiplier, SceFVector2 &texture_size, SceGxmColorFormat &format);
    std::vector<uint32_t> dump_frame(MemState &mem, Ptr<const void> address, uint32_t width, uint32_t height,
        uint32_t pitch, float multiplier);
    Address transfer_fill(const State &state, MemState &mem, const SceGxmTransferImage &dest, std::uint32_t fill_color);
};
} // namespace gl
} // namespace renderer

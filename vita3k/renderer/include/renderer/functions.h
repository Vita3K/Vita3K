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

#include <renderer/commands.h>
#include <renderer/types.h>

#include <array>
#include <string>

struct MemState;
struct FeatureState;
struct Config;
struct DisplayState;
struct GxmState;

namespace renderer {
struct Context;
class FrameHost;
struct FragmentProgram;
struct RenderTarget;
struct State;
struct VertexProgram;
struct YUVConversionCache;

bool create(std::unique_ptr<FragmentProgram> &fp, State &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend, GXPPtrMap &gxp_ptr_map);
// The blend info the shader blends with instead of the host (see shader::Hints::shader_blend), 0 if the host blends
uint32_t get_shader_blend(const State &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend);
// Whether a draw of these primitives with this fragment program interpolates its inputs as a Vita does, from the
// corners of each triangle, which a geometry shader gives the fragment shader. So do the corners of triangles drawn
// as points, where the geometry shader can give them the size of a point; the other point modes are sprites
bool uses_vita_iterators(const State &state, const FragmentProgram &fragment_program, SceGxmPrimitiveType type, SceGxmPolygonMode polygon_mode, bool maskupdate);
// Whether a draw of these primitives takes the depth a Vita computes for the pixels of its triangles, which the
// fragment shader writes from what a geometry shader gives it (see shader::VITA_DEPTH_LOCATIONS). All the filled
// triangles do, with or without a fragment program, so that the passes of a game over the same triangles agree. A
// program that writes the depth itself keeps its own.
bool uses_vita_depth(const State &state, const SceGxmProgram &fragment_program, SceGxmPrimitiveType type, SceGxmPolygonMode polygon_mode, bool maskupdate);
// Whether the draw picks the pixels of its lines as a Vita does, with a geometry shader (see shader::VITA_LINE_LOCATION).
// reads_surface is whether the shader of the draw reads the surface. The lines of the host are kept where the quads covering
// the lines would write depth or stencil outside of them.
bool uses_vita_lines(const State &state, const GxmRecordState &record, SceGxmPrimitiveType type, bool maskupdate, bool reads_surface);
// The blend info the shader blends a draw with: the one of its fragment program, or 0 for lines the host blends. Where
// the shader blends only to round as a Vita does, the host blends the lines which would otherwise be those of the host
// (see uses_vita_lines): they have the pixels of a Vita, blended as without high accuracy.
uint32_t get_draw_shader_blend(const State &state, const GxmRecordState &record, const FragmentProgram &fragment_program, const SceGxmProgram &program, SceGxmPrimitiveType type, bool maskupdate);
bool create(std::unique_ptr<VertexProgram> &vp, State &state, const SceGxmProgram &program, GXPPtrMap &gxp_ptr_map, const std::vector<SceGxmVertexAttribute> &attributes);
void create(SceGxmSyncObject *sync, State &state);
void destroy(SceGxmSyncObject *sync, State &state);
void finish(State &state, Context *context);

enum class SyncWaitResult {
    Ready,
    TimedOut,
    Shutdown
};

/**
 * \brief Wait for all subjects to be done with the given sync object.
 *
 * Return the reason the wait completed.
 */
SyncWaitResult wishlist(SceGxmSyncObject *sync_object, const uint32_t timestamp, const int32_t timeout_micros = -1);

/**
 * \brief Set list of subject with sync object to done.
 *
 * This will also signals wishlists that are waiting.
 */
void subject_done(SceGxmSyncObject *sync_object, const uint32_t timestamp);

int wait_for_status(State &state, int *status, int signal, bool wake_on_equal);
void reset_command_list(CommandList &command_list);
void submit_command_list(State &state, renderer::Context *context, CommandList &command_list);
bool is_cmd_ready(MemState &mem, CommandList &command_list);
void process_batch(State &state, MemState &mem, Config &config, CommandList &command_list);
size_t process_batches(State &state, const FeatureState &features, MemState &mem, Config &config, int64_t max_wait_ms = 500);
void start_render_thread(State &state, DisplayState &display, GxmState &gxm, MemState &mem, Config &config);
void stop_render_thread(State &state);
bool init(FrameHost &frame, std::unique_ptr<State> &state, Backend backend, const Config &config, const Root &root_paths);

void set_depth_bias(State &state, Context *ctx, bool is_front, int factor, int units);
void set_depth_func(State &state, Context *ctx, bool is_front, SceGxmDepthFunc depth_func);
void set_depth_write_enable_mode(State &state, Context *ctx, bool is_front, SceGxmDepthWriteMode enable);
void set_point_line_width(State &state, Context *ctx, bool is_front, unsigned int width);
void set_polygon_mode(State &state, Context *ctx, bool is_front, SceGxmPolygonMode mode);
void set_stencil_func(State &state, Context *ctx, bool is_front, SceGxmStencilFunc func, SceGxmStencilOp stencilFail, SceGxmStencilOp depthFail, SceGxmStencilOp depthPass, unsigned char compareMask, unsigned char writeMask);
void set_stencil_ref(State &state, Context *ctx, bool is_front, unsigned char sref);
void set_program(State &state, Context *ctx, Ptr<const void> program, const bool is_fragment);
void set_cull_mode(State &state, Context *ctx, SceGxmCullMode cull);
void set_texture(State &state, Context *ctx, const std::uint32_t tex_index, const SceGxmTexture tex);
void set_viewport_real(State &state, Context *ctx, float xOffset, float yOffset, float zOffset, float xScale, float yScale, float zScale);
void set_viewport_flat(State &state, Context *ctx);
void set_region_clip(State &state, Context *ctx, SceGxmRegionClipMode mode, unsigned int xMin, unsigned int xMax, unsigned int yMin, unsigned int yMax);
void set_two_sided_enable(State &state, Context *ctx, SceGxmTwoSidedMode mode);
void set_side_fragment_program_enable(State &state, Context *ctx, const bool is_front, SceGxmFragmentProgramMode mode);
void set_uniform_buffer(State &state, Context *ctx, const bool is_vertex_uniform, const int block_num, const std::uint32_t buffer_size, const Ptr<const void> buffer);
void set_visibility_buffer(State &state, Context *ctx, Ptr<uint32_t> visibility_address, uint32_t visibility_stride);
void set_visibility_index(State &state, Context *ctx, bool enable, uint32_t index, bool is_increment);

// The scene loads depth and stencil from load_surface if there is one, and draws to depth_stencil_surface
void set_context(State &state, Context *ctx, RenderTarget *target, SceGxmColorSurface *color_surface, SceGxmDepthStencilSurface *depth_stencil_surface,
    SceGxmDepthStencilSurface *load_surface);
void set_vertex_stream(State &state, Context *ctx, const std::size_t index, const std::size_t data_len, const Ptr<const void> stream);
void draw(State &state, Context *ctx, SceGxmPrimitiveType prim_type, SceGxmIndexFormat index_type, Ptr<const void> index_data, const std::uint32_t index_count, const std::uint32_t instance_count, const std::int32_t base_vertex = 0);
void transfer_copy(State &state, uint32_t colorKeyValue, uint32_t colorKeyMask, SceGxmTransferColorKeyMode colorKeyMode, const SceGxmTransferImage *images, SceGxmTransferType srcType, SceGxmTransferType destType);
void transfer_downscale(State &state, const SceGxmTransferImage *src, const SceGxmTransferImage *dest);
void transfer_fill(State &state, uint32_t fillColor, const SceGxmTransferImage *dest);
void sync_surface_data(State &state, Context *ctx, const SceGxmNotification vertex_notification, const SceGxmNotification fragment_notification);
void signal_notifications(State &state, MemState &mem, const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification);

// Marks the calling thread as one the renderer runs on, which must never wait for the renderer
void mark_renderer_thread();
bool is_renderer_thread();
// Whether the calling thread can wait for the render thread to store a surface
bool can_wait_for_renderer(const State &state);

// While one exists on a thread, a CPU access to the memory of a surface doesn't wait for the surface to be
// synced, it only has it synced after the next scene. For a thread that uses guest memory while it holds a
// lock the renderer thread needs, like the one of a notification wait, which would wait for the renderer.
struct NoCpuSync {
    NoCpuSync();
    ~NoCpuSync();
    NoCpuSync(const NoCpuSync &) = delete;
    NoCpuSync &operator=(const NoCpuSync &) = delete;
};

/**
 * Copies what the last scene drew to the surface at address from the host image to guest memory, if that was
 * left out before. Returns when it is done, so the CPU can read it or write over it. Does nothing if there is
 * no such surface or surface sync is not available, and when called from a renderer thread.
 */
void sync_surface_for_cpu(State &state, Address address);

bool create_context(State &state, std::unique_ptr<Context> &context);
void destroy_context(State &state, std::unique_ptr<Context> &context);
void destroy_context_during_shutdown(State &state, std::unique_ptr<Context> &context);
bool create_render_target(State &state, std::unique_ptr<RenderTarget> &rt, const SceGxmRenderTargetParams *params);
void destroy_render_target(State &state, std::unique_ptr<RenderTarget> &rt);
void destroy_render_target_during_shutdown(State &state, std::unique_ptr<RenderTarget> &rt);

Command *generic_command_allocate();
void generic_command_free(Command *cmd);
void destroy_command_payload(Command &cmd);

template <typename... Args>
bool add_command(Context *ctx, const CommandOpcode opcode, int *status, Args... arguments) {
    if (!ctx) {
        return false;
    }
    auto cmd_maked = make_command(ctx->alloc_func, ctx->free_func, opcode, status, arguments...);

    if (!cmd_maked) {
        return false;
    }

    if (!ctx->command_list.first) {
        ctx->command_list.first = cmd_maked;
        ctx->command_list.last = cmd_maked;
    } else {
        ctx->command_list.last->next = cmd_maked;
        ctx->command_list.last = cmd_maked;
    }

    return true;
}

template <typename... Args>
bool add_state_set_command(Context *ctx, const GXMState state, Args... arguments) {
    return add_command(ctx, CommandOpcode::SetState, nullptr, state, arguments...);
}

template <typename... Args>
int send_single_command(State &state, Context *ctx, const CommandOpcode opcode, bool wait, Args... arguments) {
    // Make a temporary command list
    int status = CommandErrorCodePending; // Pending.
    auto cmd = make_command(ctx ? ctx->alloc_func : generic_command_allocate, ctx ? ctx->free_func : generic_command_free,
        opcode, wait ? &status : nullptr, arguments...);

    if (!cmd) {
        return CommandErrorArgumentsTooLarge;
    }

    CommandList list;
    list.first = cmd;
    list.last = cmd;

    // Submit it
    submit_command_list(state, ctx, list);
    if (wait)
        return wait_for_status(state, &status, CommandErrorCodePending, false);
    else
        return 0;
}

struct VulkanDeviceInfo {
    std::vector<std::string> gpu_names;
    std::vector<int> mapping_method_masks;
    bool custom_driver_requested = false;
    bool custom_driver_loaded = false;
};

VulkanDeviceInfo enumerate_vulkan_devices(const std::string &custom_driver_name = {});

// A Vita draws what is up to half a viewport past each side of its viewport: its guard band reaches 1.5 w in clip
// space, where a host clips at w. With a viewport, the host is given one this many times as large around the same
// center, and the vertex shader shrinks x and y by as much (see RenderVertUniformBlock::viewport_flip).
constexpr float HOST_GUARD_BAND = 1.5f;

// The same for a draw, with what the viewport of the host is larger by: a host may end its viewport at a whole pixel,
// which loses the last row of a band that ends between two pixels, and a Vita draws the pixels of a wide line also
// past the band. The viewport is larger by a pixel, or by what the quads covering lines reach past them (see
// create_vita_line_geometry_shader). units_per_pixel, screen_width and screen_height are those of
// RenderVertUniformBlock: the viewport is larger for the size of surface the band was measured for only.
float get_clipped_guard_band(const GxmRecordState &record, bool lines, float units_per_pixel, float screen_width, float screen_height);

// The pixels of the guard band, for the scissor of a draw that no geometry shader clips to it: the first column and
// row, then those after the last, in pixels of a surface scale times the size of that of the Vita and in the
// coordinates of the viewport given to the host. A Vita snaps the corners it makes at the band to a sixteenth of a
// pixel and draws a pixel whose center is on the first edge, not one whose center is on the last. False without a
// viewport, where there is no band.
bool get_guard_band_pixels(const GxmRecordState &record, float units_per_pixel, float scale, std::array<int32_t, 4> &pixels);

namespace texture {

// Paletted textures.
void palette_texture_to_rgba_4(uint32_t *dst, const uint8_t *src, uint32_t width, uint32_t height, const uint32_t *palette);
void palette_texture_to_rgba_8(uint32_t *dst, const uint8_t *src, uint32_t width, uint32_t height, const uint32_t *palette);
void yuv420_texture_to_rgb(YUVConversionCache &cache, uint8_t *dst, const uint8_t *src, uint32_t width, uint32_t height, uint32_t layout_width, uint32_t layout_height, bool is_p3);
void yuv422_texture_to_rgba(uint8_t *dst, const uint8_t *src, uint32_t width, uint32_t height, SceGxmTextureFormat fmt);
const uint32_t *get_texture_palette(const SceGxmTexture &texture, const MemState &mem);

// Assume fmt is a bcn format
SceGxmTextureBaseFormat get_matching_decompressed_format(SceGxmTextureBaseFormat fmt);

bool is_astc_format(SceGxmTextureBaseFormat base_format);

/**
 * \brief Try to resolve Z-order of block compressed texture
 *
 * \param fmt    Texture base format.
 * \param dest   Destination texture data. Size must be sufficient enough of align(width, 4) * align(height,4) * 4 (bytes).
 * \param data   Source data to solve.
 * \param width  Texture width.
 * \param height Texture height.
 *
 * \return Void.
 */
void resolve_z_order_compressed_texture(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);

/**
 * \brief Try to decompress texture to 32-bit RGBA.
 *
 * \param fmt    Texture base format.
 * \param dest   Destination texture data. Size must be sufficient enough of align(width, 4) * align(height,4) * 4 (bytes).
 * \param data   Source data to decompress.
 * \param width  Texture width.
 * \param height Texture height.
 *
 * \return Size of source taken.
 */
uint32_t decompress_compressed_texture(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);

/**
 * \brief Decompresses all the blocks of a block compressed texture and stores the resulting pixels in 'image'.
 *
 * Output results is in format RGBA, with each channel being 8 bits.
 *
 * \param width             Texture width.
 * \param height            Texture height.
 * \param block_storage     Pointer to compressed blocks.
 * \param image             Pointer to the image where the decompressed pixels will be stored.
 * \param format_id         Id of the compressed format, in order: BC1 (DXT1), BC2 (DXT3), BC3 (DXT5), BC4U (RGTC1), BC4S (RGTC1), BC5U (RGTC2) or BC5S (RGTC2).
 */
void decompress_bc_image(uint32_t width, uint32_t height, const uint8_t *block_storage, uint32_t *image, const uint8_t format_id);

/**
 * \brief Try to decompress texture to 16-bit RGB floating point color.
 *
 * \param fmt    Texture base format.
 * \param dest   Destination texture data. Size must be sufficient enough of align(width, 4) * height * 4 (bytes).
 * \param data   Source data to decompress.
 * \param width  Texture width.
 * \param height Texture height.
 *
 * \return Void.
 */
void decompress_packed_float_e5m9m9m9(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);

/**
 * \brief Solves Z-order on all the blocks of a block compressed texture and stores the resulting pixels in 'dest'.
 *
 * Output results is in format RGBA, with each channel being 8 bits.
 *
 * \param width         Texture width.
 * \param height        Texture height.
 * \param src           Pointer to compressed blocks.
 * \param dest          Pointer to the image where the decompressed pixels will be stored.
 * \param block_size    The size of a compressed block in (8 bytes or 16 bytes)
 */
void resolve_z_order_compressed_image(uint32_t width, uint32_t height, const uint8_t *src, uint8_t *dest, const uint32_t block_size);

// Convert x8u24 (or u24x8) format to f32 (only keep the u24 part)
// Do not use a depth-stencil format as x8d24 is not supported on all GPUs for Vulkan
void convert_x8u24_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format);
void convert_U8U3U3U2_to_U8U8U8U8(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_x8u24_to_u24x8(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_f32m_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_u2f10f10f10_to_f16f16f16f16(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format);

// U1U5U5U5 textures keep their 1-bit field in bit 15 (ABGR, ARGB, 1BGR, 1RGB) or in
// bit 0 (U5U5U5U1_RGBA/BGRA, U5U5U5X1_RGB1/BGR1, for which this returns true).
bool is_u5u5u5u1(const SceGxmTextureFormat format);

// A Vita widens the 5 and 6 bit fields of U5U6U5 and U1U5U5U5 textures to 8 bits by repeating their high
// bits, where a GPU divides, which gives 230 instead of 231 for 28 of 31. So these are uploaded as U8U8U8U8,
// with the swizzle of get_upload_format: the fields of a texel, from the least significant one, become the
// bytes of the U8U8U8U8 texel, so the same swizzle names them.
bool is_expanded_to_u8u8u8u8(const SceGxmTextureBaseFormat base_format);
// Set or clear the fragment uniform bits saying that texture unit index holds a U16 or S16 texture
void set_low_byte_bits(uint32_t &low_byte_mask, const size_t index, const SceGxmTextureBaseFormat base_format);
// Set or clear the fragment uniform bits saying that the shader filters the texture of unit index (see FeatureState::emulate_vita_precision).
// host_lod is the one given to set_lod_bits. The bit of level_filter_mask says that it also filters the texels of its levels
void set_bilinear_bits(uint32_t &bilinear_mask, uint32_t &level_filter_mask, const size_t index, const SceGxmTexture &texture, const SceGxmTextureBaseFormat base_format, const bool host_lod);
// Set or clear the fragment uniform byte saying how the shader picks the levels of the texture of unit index (see
// RenderFragUniformBlock::lod_info). host_lod leaves the choice to the sampler of the host
void set_lod_bits(uint32_t *lod_info, const size_t index, const SceGxmTexture &texture, const bool host_lod);
// the format a texture is uploaded and sampled as
SceGxmTextureFormat get_upload_format(const SceGxmTextureFormat format);
void convert_to_u8u8u8u8(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format);

uint16_t get_upload_mip(const uint16_t true_mip, const uint16_t width, const uint16_t height);
// whether more than one mip level gets uploaded for this texture
bool has_uploaded_mipmaps(const SceGxmTexture &texture);
// get the size of the guest memory read when uploading every mip of every face
uint32_t texture_source_size(const SceGxmTexture &texture);
// Waits until guest memory holds what the scenes and transfers before wrote to the texture and its palette
void finish_writes_to_texture(State &state, MemState &mem, const SceGxmTexture &texture);

bool can_texture_be_unswizzled_without_decode(SceGxmTextureBaseFormat fmt, bool is_vulkan);
uint32_t get_compressed_size(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height);
uint64_t hash_texture_data(const SceGxmTexture &texture, uint32_t texture_size, const MemState &mem);
// hash texture used for texture replacement such that byte in the stride are not hashed
// this prevent texture duplication in case there are random bytes in the stride
uint64_t hash_texture_nostride(const SceGxmTexture &texture, const MemState &mem);
bool convert_base_texture_format_to_base_color_format(SceGxmTextureBaseFormat format, SceGxmColorBaseFormat &color_format);

} // namespace texture

} // namespace renderer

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

#include <renderer/gl/compile_worker.h>
#include <renderer/gl/overlay_renderer.h>
#include <renderer/gl/screen_render.h>
#include <renderer/gl/surface_cache.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include "types.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace renderer::gl {

struct GLReadbackBuffer final : public ReadbackBuffer {
    GLuint pbo = 0;

    ~GLReadbackBuffer() override;
    const uint8_t *map(size_t size) override;
    void unmap() override;

private:
    bool mapped = false;
    // the content when the buffer can't be mapped
    std::vector<uint8_t> copy;
};

struct DownscaleTarget {
    uint32_t width;
    uint32_t height;
    GLenum internal_format;
    GLuint texture;
    GLuint framebuffer;
};

// Where the primitives of a draw are counted, to tell whether any two of them overlap (see primitives_overlap in
// draw.cpp): a framebuffer with the formats of the one the draw is for, which is all that it shares with it
struct GLOverlapTarget {
    GLuint framebuffer = 0;
    GLuint color = 0;
    GLuint depth_stencil = 0;
    GLuint query = 0;
    GLint color_format = 0;
    GLint depth_stencil_format = 0;
    GLint width = 0;
    GLint height = 0;
};

struct GLState : public renderer::State {
    // OpenGL ES can't read most of the formats back, so guest memory never holds the pixels of a surface and there is no surface sync
#ifdef __ANDROID__
    static constexpr bool can_store_surfaces = false;
#else
    static constexpr bool can_store_surfaces = true;
#endif

    GLOverlapTarget overlap_target;
    ShaderCache fragment_shader_cache;
    // the geometry shaders giving the fragment shaders the corners of the triangles: for the inputs they take,
    // with the depth of the depth replacement or not, as SPIR-V or not
    std::map<std::tuple<std::vector<uint32_t>, bool, bool>, SharedGLObject> vita_iterator_shaders;
    // and those turning lines into the quads their pixels are picked from
    std::map<std::tuple<std::vector<uint32_t>, bool, bool, bool>, SharedGLObject> vita_line_shaders;
    ShaderCache vertex_shader_cache;
    ProgramCache program_cache;
    // per-pixel tests that may discard disable early depth, so shaders only get them once the game needs them
    bool mask_used = false;
    bool side_disable_used = false;
    void update_shader_version();
    // guest contexts share the host bindings: the one that last set them up, a switch invalidates what the new one cached
    GLContext *last_scene_context = nullptr;

    GLTextureCache texture_cache;
    GLSurfaceCache surface_cache;

    ScreenRenderer screen_renderer;
    OverlayRenderer overlay_renderer;

    bool context_is_current = false;
    // Back-face GXM bias commands do not change the applied OpenGL offset.
    bool depth_bias_active = false;
#ifndef __ANDROID__
    PFNGLCLEARDEPTHPROC clear_depth_unclamped = nullptr;
#else
    void (*clear_depth_unclamped)(double) = nullptr;
#endif

    uint32_t get_features_mask() override {
        // the first is always set: the shaders made before a negated 0 kept its sign have no such bit
        return 128u | (surface_cache.support_unclamped_depth ? 1u : 0u) | (features.support_zero_to_one_depth ? 2u : 0u) | (features.use_f16_conversion ? 4u : 0u) | (features.emulate_vita_precision ? 8u : 0u)
            // always set: the shaders made before the viewport grew by the guard band (renderer::HOST_GUARD_BAND)
            // have no such bit, and are not for it
            | 16u
            // always set too: the vertex shaders read where to snap the vertices from the uniform block
            | 32u
            // and the size of the corners of TRIANGLE_POINT triangles
            | 64u
            | (features.emulate_vita_depth ? 256u : 0u)
            // always set: the uniform blocks tell how lines are drawn and textures filtered, which moves what follows
            | 512u
            // the vertex shaders write nothing for the geometry shaders of high accuracy then
            | (features.emulate_vita_precision && !features.support_vita_iterators ? 1024u : 0u);
    }

    // the limits of the viewports of the context
    HostViewportLimits viewport_limits;

    // Does the context have the texture unit the SPIR-V shaders read the mask from?
    bool support_mask_sampler = false;
    // AMD runs some SPIR-V programs wrong (see needs_fallback_glsl_on_amd), which are then built from GLSL
    bool spirv_amd_glsl_fallback = false;
    // the SPIR-V shaders loaded by the precompilation that need GLSL on AMD
    std::set<Sha256Hash> spirv_glsl_fallback_shaders;
    bool support_vertex_attrib_binding = false;
    bool shaders_cache_hashs_dirty = false;

    std::vector<DownscaleTarget> downscale_targets;
    GLuint readback_framebuffer = 0;
    GLuint samples_readback_framebuffer = 0;
    // The samples of the last load, kept to not allocate them for each one
    std::vector<uint8_t> loaded_samples;
    std::vector<uint32_t> loaded_depth_stencil;
    GLuint upload_buffer = 0;
    std::vector<GLuint> free_visibility_queries;

    // Does the driver expose GL_ARB_parallel_shader_compile (or its KHR variant)?
    bool support_parallel_shader_compile = false;
    // What the user asked for. set_async_compilation can be called from any thread, so it
    // only records the request, which the render thread applies between draws.
    std::atomic<bool> async_compilation_requested{ false };
    // Translate shaders on worker threads and drop draws whose program is not ready.
    // Does not need any extension. Only used by the render thread.
    bool use_async_compilation = false;
    // Skip the GL status queries that would block the render thread. Only possible
    // with GL_ARB_parallel_shader_compile.
    bool defer_gl_status_checks = false;

    // Programs whose linking is in flight, polled from the render thread.
    std::vector<PendingProgram> pending_programs;

    // gxp -> GLSL/SPIR-V translations in flight. Guarded by shader_translations_mutex.
    // Entries are shared so that a worker can safely finish writing to one that has
    // already been dropped from the map.
    std::mutex shader_translations_mutex;
    // Keyed by the format too, as the setting can change while a translation is in flight.
    std::map<std::pair<Sha256Hash, bool>, std::shared_ptr<ShaderTranslation>> shader_translations;

    std::unique_ptr<CompileWorker> compile_worker;
    bool compile_worker_unavailable = false;
    // Programs being linked by compile_worker, by job id
    std::map<uint64_t, WorkerProgram> worker_programs;
    uint64_t next_worker_job = 0;
    // Translated sources of the fragment [0] and vertex [1] shaders, to link new pairs on the worker
    std::map<std::pair<Sha256Hash, bool>, std::shared_ptr<const ShaderTranslation>> shader_sources[2];
    // Format of the stage objects in the shader caches, they cannot be mixed in a program
    bool shader_cache_spirv = false;

    // Serializes starting and stopping the translation threads, which the render thread and the
    // thread closing the game can both do. The workers never take it.
    std::mutex shader_translate_lifecycle_mutex;
    std::vector<std::thread> shader_translate_threads;
    std::mutex shader_translate_queue_mutex;
    std::condition_variable shader_translate_queue_cond;
    std::deque<ShaderTranslateRequest *> shader_translate_queue;
    bool shader_translate_abort = false;

    bool init() override;
    void cleanup() override;
    void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) override;

    TextureCache *get_texture_cache() override {
        return &texture_cache;
    }

    void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) override;
    void swap_window() override;
    bool set_current() override;
    void done_current() override;
    std::vector<uint32_t> dump_frame(DisplayState &display, uint32_t &width, uint32_t &height) override;

    int get_supported_filters() override;
    void set_screen_filter(const std::string_view &filter) override;
    int get_max_anisotropic_filtering() override;
    void set_anisotropic_filtering(int anisotropic_filtering) override;
    int get_max_2d_texture_width() override;
    void set_async_compilation(bool enable) override;
    // Render thread only: applies what set_async_compilation recorded
    void apply_async_compilation();

    // Move every pending program that the driver has finished linking to its final state.
    // Must be called from the render thread. Cheap when nothing is pending.
    void poll_pending_programs();
    // Created on first use, as it needs the render context to be current. Null if not supported.
    CompileWorker *get_compile_worker();

    void start_shader_translate_threads();
    void stop_shader_translate_threads();
    // Entry point of each shader translation worker.
    void shader_translate_thread();
    // Hand a request over to the workers. Takes ownership of the request.
    void enqueue_shader_translation(ShaderTranslateRequest *request);

    std::string_view get_gpu_name() override;

    void precompile_shader(const ShadersHash &hash, const Config &cfg) override;
    void precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &cfg, const PrecompileProgress &on_progress) override;
    void preclose_action() override;

    void end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) override;
    bool can_store_samples(bool) const override {
        return can_store_surfaces;
    }
    void set_surface_sync_state(bool disable) override {
        disable_surface_sync = disable || !can_store_surfaces;
    }
    void load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) override;
    void store_surface(const SurfaceDesc &surface) override;
    bool wait_fence(uint64_t fence, bool wait) override;
    uint32_t take_query_result(uint32_t query) override;
    // Starts the copy of the texture that holds the surface to a readback buffer, nothing if its format can't be stored
    std::optional<SurfaceStore> start_color_store(GLuint texture, const SurfaceDesc &surface);
    // The same for depth or stencil samples, nothing if no texture has them
    std::optional<SurfaceStore> start_samples_store(const SurfaceDesc &surface);
    // A buffer of at least size bytes, bound for the GPU to write to
    std::unique_ptr<ReadbackBuffer> bind_readback_buffer(size_t size);
    // Copies the surface from guest memory to the texture that holds it, false if it can't
    bool load_color_surface(MemState &mem, GLuint texture, const SurfaceDesc &surface);
    const DownscaleTarget &get_downscale_target(uint32_t width, uint32_t height, GLenum internal_format);
};

} // namespace renderer::gl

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
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace renderer::gl {

struct PendingReadback {
    GLuint pbo;
    size_t capacity;
    size_t size;
    GLsync fence;
    SceGxmColorSurface surface;
    uint32_t width;
    uint32_t height;
    int multiplier;
    bool use_temp;
    Address begin;
    Address end;
    SceGxmNotification vertex_notification;
    SceGxmNotification fragment_notification;
    std::vector<GLContext::VisibilityQuery> visibility;
    bool watch_reads = false;
};

struct ReadbackBuffer {
    GLuint pbo;
    size_t capacity;
};

struct DownscaleTarget {
    uint32_t width;
    uint32_t height;
    GLenum internal_format;
    GLuint texture;
    GLuint framebuffer;
};

struct CpuReadWatch {
    std::mutex mutex;
    struct Range {
        Address end;
        Address surface_end;
        uint32_t scenes = 0;
    };
    // pages watched for each surface
    std::map<Address, Range> watched;
    // readbacks of each surface since the CPU last read it
    std::map<Address, uint32_t> read;
    // surfaces whose watch an access outside them dropped
    std::set<Address> unwatched;
};

struct GLState : public renderer::State {
    ShaderCache fragment_shader_cache;
    // the geometry shaders giving the fragment shaders the corners of the triangles: for the inputs they take,
    // with the depth of the depth replacement or not, as SPIR-V or not
    std::map<std::tuple<std::vector<uint32_t>, bool, bool>, SharedGLObject> vita_iterator_shaders;
    // and those turning lines into the quads their pixels are picked from
    std::map<std::tuple<std::vector<uint32_t>, bool, bool>, SharedGLObject> vita_line_shaders;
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
        return (surface_cache.support_unclamped_depth ? 1u : 0u) | (features.support_zero_to_one_depth ? 2u : 0u) | (features.emulate_vita_precision ? 4u : 0u);
    }

    // Does the context have the texture unit the SPIR-V shaders read the mask from?
    bool support_mask_sampler = false;
    // AMD reads every sampler of a SPIR-V program from the 2D texture of its unit, the programs with
    // cube samplers are then built from GLSL
    bool spirv_samplers_read_2d = false;
    // the SPIR-V shaders loaded by the precompilation that sample cube maps
    std::set<Sha256Hash> spirv_cube_shaders;
    bool support_vertex_attrib_binding = false;
    bool shaders_cache_hashs_dirty = false;

    std::deque<PendingReadback> pending_readbacks;
    std::vector<ReadbackBuffer> free_readback_buffers;
    std::vector<uint8_t> readback_scratch;
    std::vector<DownscaleTarget> downscale_targets;
    GLuint raw_readback_framebuffer = 0;
    std::shared_ptr<CpuReadWatch> cpu_read_watch = std::make_shared<CpuReadWatch>();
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

    bool has_pending_readbacks() const override {
        return !pending_readbacks.empty();
    }
    void complete_readbacks(MemState &mem, bool wait) override;
    void complete_readbacks_overlapping(MemState &mem, Address begin, Address end) override;
    bool defer_notifications(const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification) override;
    // the results are written to guest memory once the GPU is done with the scene
    void queue_visibility_results(GLContext &context);
    GLuint get_downscale_framebuffer(uint32_t width, uint32_t height, GLenum internal_format);
};

} // namespace renderer::gl

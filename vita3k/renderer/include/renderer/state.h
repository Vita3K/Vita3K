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

#include <features/state.h>
#include <renderer/commands.h>
#include <renderer/completion.h>
#include <renderer/frame_host.h>
#include <renderer/surface_tracking.h>
#include <renderer/types.h>
#include <threads/queue.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

struct DialogState;
struct DisplayState;
struct GxmState;
struct Config;

namespace overlay {
class display_manager;
}

namespace app {
class AppSessionController;
}

enum struct MappingMethod : int {
    Disabled,
    DoubleBuffer,
    ExernalHost,
    PageTable,
    NativeBuffer // Only available in android
};

namespace renderer {

struct PerformanceOverlayState {
    bool enabled = false;
    int position = 0;
    int detail = 0;

    // Set once the first measurement is in; fps itself rounds to 0 during heavy loads.
    bool has_data = false;
    uint32_t fps = 0;
    uint32_t avg_fps = 0;
    uint32_t min_fps = 0;
    uint32_t max_fps = 0;
    uint32_t ms_per_frame = 0;
    std::array<float, 20> fps_values = {};
    uint32_t fps_values_count = 0;
    uint32_t current_fps_offset = 0;
};

class TextureCache;

struct ProcessSurfaceState {
    CpuReadWatch cpu_read_watch;
    SurfaceWrites surface_writes;
};

enum struct Filter : int {
    NEAREST = 1 << 0,
    BILINEAR = 1 << 1,
    BICUBIC = 1 << 2,
    FXAA = 1 << 3,
    SMAA = 1 << 4,
    FSR = 1 << 5,
};

struct State {
    fs::path cache_path;
    fs::path log_path;
    fs::path shared_path;
    fs::path static_assets;
    fs::path vita_fs_path;
    fs::path shaders_path;
    fs::path shaders_log_path;

    FrameHost *frame = nullptr;

    Backend current_backend;
    FeatureState features;
    float res_multiplier;
    // The size of an image or an area in host pixels, at least one. Surfaces of a single pixel need that below 1x.
    uint32_t scale_size(uint32_t size) const { return std::max(static_cast<uint32_t>(size * res_multiplier), 1u); }
    // The first host pixel of a pixel of a surface of this size, and the one after its last one
    std::pair<uint32_t, uint32_t> scale_pixel(uint32_t pixel, uint32_t size) const;
    // The start and the size in the image for a texture that is a part of a surface of this size.
    // With several samples in a pixel, all of them are in samples.
    std::pair<uint32_t, uint32_t> scale_part(uint32_t first, uint32_t length, uint32_t size, uint32_t samples = 1) const;
    // Where a texture is in the image of a color surface, in pixels of the texture. It starts at this column and row.
    layout::Rect scale_texture(const SurfaceDesc &surface, const SceGxmTexture &texture, std::pair<uint32_t, uint32_t> start) const;
    bool disable_surface_sync;
    bool stretch_the_display_area;
    bool fullscreen_hd_res_pixel_perfect;
    bool fullscreen = false;

    // The rectangle a frame of the given aspect fills in a drawable of width by height
    DisplayRect display_rect(float aspect, uint32_t width, uint32_t height) const;

    Context *context;

    GXPPtrMap gxp_ptr_map;
    Queue<CommandList> command_buffer_queue;
    std::condition_variable command_finish_one;
    std::mutex command_finish_one_mutex;

    std::condition_variable notification_ready;
    std::mutex notification_mutex;
    // How many frames the game ended, and of how many the vertices were read, see wait_for_vertices().
    // Protected by notification_mutex, they wrap around.
    uint32_t frames_ended = 0;
    uint32_t frames_read = 0;
    // Counts the scenes and notifications that are done for the guest, also protected by it
    uint32_t signal_count = 0;

    // What the guest sees once the GPU is done
    CompletionQueue completions;
    ReadbackBufferPool readback_buffers;
    std::mutex process_surfaces_mutex;
    std::unordered_map<const MemState *, std::shared_ptr<ProcessSurfaceState>> process_surfaces;
    std::shared_ptr<ProcessSurfaceState> surface_state(const MemState &mem) {
        const std::lock_guard lock(process_surfaces_mutex);
        auto &surfaces = process_surfaces[&mem];
        if (!surfaces)
            surfaces = std::make_shared<ProcessSurfaceState>();
        return surfaces;
    }
    std::vector<std::shared_ptr<ProcessSurfaceState>> all_surface_states() {
        const std::lock_guard lock(process_surfaces_mutex);
        std::vector<std::shared_ptr<ProcessSurfaceState>> result;
        result.reserve(process_surfaces.size());
        for (const auto &[_, surfaces] : process_surfaces)
            result.push_back(surfaces);
        return result;
    }
    void clear_surface_states() {
        const std::lock_guard lock(process_surfaces_mutex);
        process_surfaces.clear();
    }
    void clear_surface_state(const MemState &mem) {
        const std::lock_guard lock(process_surfaces_mutex);
        process_surfaces.erase(&mem);
    }
    // Whether the CPU accesses to the surfaces can be seen, by protecting their memory
    bool can_protect_memory = true;
    // Whether queries count the visible pixels. OpenGL ES only tells whether there are any.
    bool counts_visible_pixels = true;

    std::vector<ShadersHash> shaders_cache_hashs;
    // features mask the generated shaders of each backend (indexed by Backend) in the cache were made with
    std::array<uint32_t, 2> shaders_cache_features{ ~0u, ~0u };
    // the generated shaders of this backend were made with other features and could not be removed:
    // they are not read, and the manifest keeps their features so that they are removed next time
    bool generated_shaders_stale = false;
    std::string shader_version;

    int last_scene_id = 0;

    // on Vulkan, this is actually the number of pipelines compiled
    uint32_t shaders_count_compiled = 0;
    uint32_t programs_count_pre_compiled = 0;

    std::atomic<bool> should_display{ false };

    std::atomic<bool> async_flip_requested{ false };
    std::atomic<int> pending_vsync{ -1 };
    std::atomic<bool> screenshot_requested{ false };
    std::function<void()> screenshot_callback;

    std::unique_ptr<std::thread> render_thread;
    // Set by the render loop itself, so that other threads can tell whether they are on it without
    // reading render_thread, which is assigned after the loop starts
    std::atomic<std::thread::id> render_thread_id{};
    std::atomic<bool> render_abort{ false };
    // work that needs the render thread's GL context, requested from other threads
    std::mutex render_tasks_mutex;
    std::vector<std::function<void()>> render_tasks;
    // lets the batch loop hand over to the render loop, which runs the tasks
    std::atomic<bool> render_tasks_pending{ false };
    std::function<void()> frontend_frame_callback;

    // Precompiling first loads the shaders (from the cache or translated again), then compiles them
    enum class PrecompileStage {
        Loading,
        Compiling,
    };
    using PrecompileProgress = std::function<void(PrecompileStage stage, int done, int total)>;

    std::vector<ShadersHash> precompile_queue;
    bool precompile_requested = false;
    std::atomic<bool> precompile_complete{ false };
    int precompile_progress = 0;
    int precompile_total = 0;
    std::vector<uint8_t> precompile_bg_data;

    // only support disabled by default
    int supported_mapping_methods_mask = 1;
    MappingMethod mapping_method = MappingMethod::Disabled;

    // used for driver bug workaround
    bool is_adreno_stock = false;
    bool is_adreno_turnip = false;

    // Non-owning pointer to the overlay display manager
    overlay::display_manager *overlay_manager = nullptr;
    bool show_compile_shaders = true;

    // front touchscreen pointer driven by the gamepad right stick, written by the touch module
    // (positions are normalized 0..1 on the touchscreen) and drawn as an overlay
    std::atomic<bool> stick_cursor_visible{ false };
    std::atomic<bool> stick_cursor_pressed{ false };
    std::atomic<bool> stick_cursor_rear{ false };
    std::atomic<float> stick_cursor_x{ 0.5f };
    std::atomic<float> stick_cursor_y{ 0.5f };

    uint32_t m_shaders_compiled_count = 0;
    std::chrono::steady_clock::time_point m_shaders_compiled_time{};

    std::atomic<bool> paused{ false };
    std::optional<std::reference_wrapper<app::AppSessionController>> app_session_controller;

    // Non-owning pointer to dialog state for native common dialog overlays.
    DialogState *common_dialog = nullptr;
    int sys_date_format = 0;
    int sys_lang = 0;
    int sys_button = 0;

    PerformanceOverlayState perf_overlay;

    void update_overlays();
    void init_overlay_font_dirs();

    virtual bool init() = 0;
    virtual void cleanup(bool preserve_frontend = false) {};
    virtual void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) = 0;

    virtual TextureCache *get_texture_cache() = 0;

    virtual void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) = 0;
    virtual void swap_window() = 0;
    virtual bool set_current() { return true; }
    virtual void done_current() {}
    // perform a screenshot of the (upscaled) frame to be rendered and return it in a vector in its rgba8 format
    virtual std::vector<uint32_t> dump_frame(DisplayState &display, uint32_t &width, uint32_t &height, bool include_background) = 0;
    // return a mask of the features which can influence the compiled shaders
    virtual uint32_t get_features_mask() {
        return 0;
    }
    // return a bitmask with the Filter enum values of the supported enum filters
    virtual int get_supported_filters() = 0;
    virtual void set_screen_filter(const std::string_view &filter) = 0;
    virtual int get_max_anisotropic_filtering() = 0;
    virtual void set_anisotropic_filtering(int anisotropic_filtering) = 0;
    virtual int get_max_2d_texture_width() = 0;
    virtual void set_async_compilation(bool enable) {}
    virtual void set_surface_sync_state(bool disable) {
        disable_surface_sync = disable;
    }
    void set_vsync_state(bool enable) {
        pending_vsync.store(enable ? 1 : 0, std::memory_order_relaxed);
    }
    void set_stretch_display(bool enable) {
        stretch_the_display_area = enable;
    }
    void stretch_hd_pixel_perfect(bool enable) {
        fullscreen_hd_res_pixel_perfect = enable;
    }
    void set_fullscreen(bool enable) {
        fullscreen = enable;
    }
    virtual bool map_memory(MemState &mem, Ptr<void> address, uint32_t size) {
        return true;
    }
    virtual bool unmap_memory(MemState &mem, Ptr<void> address) { return true; }
#ifdef __ANDROID__
    virtual bool support_custom_drivers() { return false; }
    void set_turbo_mode(bool set);
#endif

    // Ends the scene of context on the GPU and queues the pixels of surface if store is true. With watch_reads, the CPU
    // reads of the surface are watched once its pages hold them. A scene with visibility tests is waited for too.
    virtual void end_scene(Context &context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) = 0;
    // Whether depth and stencil samples can be stored to guest memory and loaded from it
    virtual bool can_store_samples(bool depth) const = 0;
    // Copies depth and stencil samples from guest memory to the image of surface, before the first draw of the scene. The ones
    // that loaded doesn't have become the background values.
    virtual void load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) = 0;
    // Queues the store of the last pixels or samples drawn to surface, outside of its scene
    virtual void store_surface(MemState &mem, const SurfaceDesc &surface) = 0;
    // Whether the GPU is done with the fence, which is then not used again. Waits a while for it if wait is true.
    virtual bool wait_fence(uint64_t fence, bool wait) = 0;
    // The visible samples that a query of a finished scene counted. Then the query can be used again.
    virtual uint32_t take_query_result(uint32_t query) = 0;

    virtual uint32_t get_gpu_version() {
        return 0;
    }

    virtual std::string_view get_gpu_name() = 0;

    virtual void precompile_shader(const ShadersHash &hash, const Config &cfg) = 0;
    virtual void precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &cfg, const PrecompileProgress &on_progress) {
        const int total = static_cast<int>(hashes.size());
        int done = 0;
        for (const ShadersHash &hash : hashes) {
            if (render_abort.load(std::memory_order_relaxed))
                break;
            precompile_shader(hash, cfg);
            if (on_progress)
                on_progress(PrecompileStage::Compiling, ++done, total);
        }
    }
    virtual void preclose_action() = 0;

    virtual ~State() = default;

    fs::path texture_folder() const {
        return shared_path / "textures";
    }

    void init_paths(const Root &root_paths) {
        cache_path = root_paths.get_cache_path();
        log_path = root_paths.get_log_path();
        shared_path = root_paths.get_shared_path();
        static_assets = root_paths.get_static_assets_path();
        vita_fs_path = root_paths.get_vita_fs_path();
    }

    void set_app(const char *title_id, const char *self_name) {
        shaders_path = cache_path / "shaders" / title_id / self_name;
        shaders_log_path = log_path / "shaderlog" / title_id / self_name;
    }
};
} // namespace renderer

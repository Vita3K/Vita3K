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

#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/vulkan/gxm_to_vulkan.h>
#include <renderer/vulkan/overlay_renderer.h>
#include <renderer/vulkan/pipeline_cache.h>
#include <renderer/vulkan/screen_renderer.h>
#include <renderer/vulkan/surface_cache.h>
#include <renderer/vulkan/types.h>

#include <chrono>
#include <unordered_map>

struct Config;

namespace renderer::vulkan {

enum class LinuxSurfaceType {
    Unknown,
    Wayland,
    Xlib,
    Xcb
};

struct Viewport {
    uint32_t offset_x;
    uint32_t offset_y;
    uint32_t width;
    uint32_t height;
    uint32_t texture_width;
    uint32_t texture_height;
};

struct VKState : public renderer::State {
    MemState *mem;

    // every live context, they all use the fences of the frames
    std::vector<VKContext *> contexts;

    // 0 = automatic, > 0 = order in instance.enumeratePhysicalDevices
    int gpu_idx;

    VKSurfaceCache surface_cache;
    PipelineCache pipeline_cache;
    VKTextureCache texture_cache;

    vk::Instance instance;
    vk::Device device;

    ScreenRenderer screen_renderer;
    OverlayRenderer overlay_renderer;

    // Used for memory allocation and general query later.
    vk::PhysicalDevice physical_device;
    vk::PhysicalDeviceProperties physical_device_properties;
    vk::PhysicalDeviceFeatures physical_device_features;
    vk::PhysicalDeviceMemoryProperties physical_device_memory;
    std::vector<vk::QueueFamilyProperties> physical_device_queue_families;
    vk::Format deep_stencil_use;
    // Whether images of this format can be scaled with a blit
    bool can_scale_depth = false;

    vma::Allocator allocator;

    uint32_t general_family_index = 0;
    uint32_t transfer_family_index = 0;
    uint32_t general_queue_last = 0;
    uint32_t transfer_queue_last = 0;
    vk::Queue general_queue;
    vk::Queue transfer_queue;

    // general_queue and transfer_queue currently resolve to the same VkQueue.
    // Vulkan requires external synchronization for host access to that queue.
    std::mutex queue_mutex;

    // These might be merged into one queue, but for now they are different.
    vk::CommandPool general_command_pool;
    // Transfer pool has transient bit set.
    vk::CommandPool transfer_command_pool;
    // command pool which can be used from multiple thread
    vk::CommandPool multithread_command_pool;
    std::mutex multithread_pool_mutex;

    // objects for which one copy is needed for every frame being rendered at the same time
    std::array<FrameObject, MAX_FRAMES_RENDERING> frames;
    // shared by all the contexts, like the frame objects
    uint64_t frame_timestamp = 1;
    // frame_timestamp % MAX_FRAMES_RENDERING
    int current_frame_idx = 1;

    // vector of descriptor pools used for the frame descriptor, they are not really used anywhere
    // but it's better to keep a reference to them somewhere
    std::deque<vk::DescriptorPool> frame_descriptor_pools;

    // The pools of the visibility queries. Their numbers start at 1 and go on from one pool to the next.
    std::vector<vk::QueryPool> query_pools;
    std::vector<uint32_t> free_queries;
    // The completion thread gives the queries back
    std::mutex query_mutex;

    // only used when memory mapping is enabled
    std::map<Address, MappedMemory, std::greater<Address>> mapped_memories;
    std::unordered_map<MemState *, std::map<Address, MappedMemory, std::greater<Address>>> process_mapped_memories;
    // used with double buffer memory trapping
    BufferTrapping buffer_trapping;
    // modify the behavior of trapping on vertex buffers if there are shader stores
    bool has_shader_store = false;

    vkutil::Buffer default_buffer;
    vkutil::Image default_image;
    // bound in place of the mask of the render targets which have none
    vkutil::Image default_mask;
    vkutil::Image default_cube_image;
    vkutil::Image default_raw_image;

    bool support_fsr = false;
    bool support_unclamped_depth = false;
    // support for the VK_KHR_uniform_buffer_standard_layout extension, needed for memory mapping and texture viewport
    bool support_standard_layout = false;
    bool supports_shader_interlock = false;
    bool support_rasterized_order_access = false;
    color::NativeSurfaceFormats native_surface_formats;
    bool support_gpu_checkpoints = false;
    // Protected by queue_mutex; report a lost device only once across renderer threads.
    bool device_lost_reported = false;
    LinuxSurfaceType linux_surface_type = LinuxSurfaceType::Unknown;

#ifdef __ANDROID__
    bool support_android_buffer_import = false;
    bool support_unix_fd_import = false;
#endif

    VKState(int gpu_idx);

    bool init() override;
    bool create(std::unique_ptr<renderer::State> &state, const Config &config);
    void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) override;
    void cleanup(bool preserve_frontend = false) override;
    void end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) override;
    bool can_store_samples(bool depth) const override;
    void load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) override;
    void store_surface(MemState &mem, const SurfaceDesc &surface) override;
    bool wait_fence(uint64_t fence, bool wait) override;
    uint32_t take_query_result(uint32_t query) override;
    // A query that nothing uses, it has to be reset first
    uint32_t get_free_query();
    // The pool of a query and its place there
    std::pair<vk::QueryPool, uint32_t> find_query(uint32_t query);
    vk::Result wait_for_fences(vk::ArrayProxy<const vk::Fence> fences, uint64_t timeout);
    void report_device_lost(std::string_view operation);

    TextureCache *get_texture_cache() override {
        return &texture_cache;
    }

    void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) override;
    void swap_window() override;
    std::vector<uint32_t> dump_frame(DisplayState &display, uint32_t &width, uint32_t &height, bool include_background) override;

    uint32_t get_features_mask() override;
    int get_supported_filters() override;
    void set_screen_filter(const std::string_view &filter) override;
    int get_max_anisotropic_filtering() override;
    void set_anisotropic_filtering(int anisotropic_filtering) override;
    int get_max_2d_texture_width() override;
    void set_async_compilation(bool enable) override;

    bool map_memory(MemState &mem, Ptr<void> address, uint32_t size) override;
    bool unmap_memory(MemState &mem, Ptr<void> address) override;
    // return the matching buffer and offset for the memory location
    std::tuple<vk::Buffer, uint32_t> get_matching_mapping(MemState &mem, const Ptr<void> address, uint64_t size = 1);
    // return the GPU buffer device address matching this one
    uint64_t get_matching_device_address(MemState &mem, const Address address);
#ifdef __ANDROID__
    bool support_custom_drivers() override;
#endif
    std::string_view get_gpu_name() override;
    uint32_t get_gpu_version() override;

    void precompile_shader(const ShadersHash &hash, const Config &cfg) override;
    void precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &cfg, const PrecompileProgress &on_progress) override;
    void preclose_action() override;

    inline FrameObject &frame() {
        return frames[current_frame_idx];
    }
};
} // namespace renderer::vulkan

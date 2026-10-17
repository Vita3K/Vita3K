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

#include "renderer/vulkan/screen_renderer.h"

#include "renderer/vulkan/state.h"
#include "util/log.h"
#include "vkutil/vkutil.h"

#include <mutex>

#include <cstdint>
#include <exception>

#ifdef _WIN32
#include <vulkan/vulkan_win32.h>
#elif defined(__APPLE__)
#include <vkutil/native_surface.h>
#include <vulkan/vulkan_metal.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#if defined(HAVE_X11)
#include <vulkan/vulkan_xlib.h>
#if defined(VK_USE_PLATFORM_XCB_KHR)
#include <vulkan/vulkan_xcb.h>
#endif
#endif
#if defined(HAVE_WAYLAND)
#include <vulkan/vulkan_wayland.h>
#endif
#endif

#ifdef __ANDROID__
#include <jni.h>

static std::atomic<bool> has_surface{ false };

extern "C" JNIEXPORT void JNICALL
Java_org_vita3k_emulator_EmuSurface_setSurfaceStatus(JNIEnv *, jobject, jboolean surface_present) {
    has_surface.store(surface_present, std::memory_order_release);
}
#endif

namespace renderer::vulkan {

namespace {

bool window_has_drawable_size(const VKState &state) {
    const auto *frame_host = static_cast<const renderer::State &>(state).frame;
    return frame_host->drawable_width() > 0 && frame_host->drawable_height() > 0;
}

} // namespace

#ifdef __ANDROID__
bool has_android_surface() {
    return has_surface.load(std::memory_order_acquire);
}
#endif

ScreenRenderer::ScreenRenderer(VKState &state)
    : state(state) {
}

bool ScreenRenderer::create() {
    if (this->surface)
        destroy_surface();

    auto *frame_host = static_cast<renderer::State &>(state).frame;

    const renderer::DisplayHandle display_handle = frame_host->handle();
    bool surface_created = false;

    if (const auto *provider = frame_host->vulkan_surface_provider()) {
        this->surface = vk::SurfaceKHR(provider->create_surface(static_cast<VkInstance>(state.instance)));
        if (!this->surface)
            return false;
        surface_created = true;
    } else if (const auto *handle = std::get_if<renderer::Win32DisplayHandle>(&display_handle)) {
#ifdef _WIN32
        vk::Win32SurfaceCreateInfoKHR create_info{};
        create_info.hinstance = GetModuleHandle(nullptr);
        create_info.hwnd = reinterpret_cast<HWND>(handle->hwnd);
        this->surface = state.instance.createWin32SurfaceKHR(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::MacOSDisplayHandle>(&display_handle)) {
#ifdef __APPLE__
        void *metal_layer = get_metal_layer_from_view(handle->view);
        if (!metal_layer) {
            LOG_ERROR("Failed to get CAMetalLayer from NSView");
            return false;
        }

        vk::MetalSurfaceCreateInfoEXT create_info{};
        create_info.pLayer = static_cast<const CAMetalLayer *>(metal_layer);
        this->surface = state.instance.createMetalSurfaceEXT(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::WaylandDisplayHandle>(&display_handle)) {
#if defined(HAVE_WAYLAND)
        vk::WaylandSurfaceCreateInfoKHR create_info{};
        create_info.display = static_cast<struct wl_display *>(handle->display);
        create_info.surface = static_cast<struct wl_surface *>(handle->surface);
        this->surface = state.instance.createWaylandSurfaceKHR(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::X11DisplayHandle>(&display_handle)) {
#if defined(HAVE_X11)
        if (state.linux_surface_type == LinuxSurfaceType::Xlib && handle->display) {
            vk::XlibSurfaceCreateInfoKHR create_info{};
            create_info.dpy = static_cast<Display *>(handle->display);
            create_info.window = static_cast<Window>(handle->window);
            this->surface = state.instance.createXlibSurfaceKHR(create_info);
            surface_created = true;
        }
#if defined(VK_USE_PLATFORM_XCB_KHR)
        else if (state.linux_surface_type == LinuxSurfaceType::Xcb && handle->connection) {
            vk::XcbSurfaceCreateInfoKHR create_info{};
            create_info.connection = static_cast<xcb_connection_t *>(handle->connection);
            create_info.window = static_cast<xcb_window_t>(handle->window);
            this->surface = state.instance.createXcbSurfaceKHR(create_info);
            surface_created = true;
        }
#endif
#endif
    }

    if (!surface_created) {
        LOG_ERROR("Failed to create Vulkan surface from frame host");
        return false;
    }

    if (!this->surface) {
        LOG_ERROR("Failed to create Vulkan surface from native window handle");
        return false;
    }

    return true;
}

bool ScreenRenderer::setup() {
    const auto surface_formats = state.physical_device.getSurfaceFormatsKHR(surface);

    bool surface_format_found = false;

    // check for linear filtering on depth support
    // usefull because some device crashed if it's not supported
    const vk::FormatProperties d24u8_support = state.physical_device.getFormatProperties(vk::Format::eD24UnormS8Uint);
    const vk::FormatProperties d32u8_support = state.physical_device.getFormatProperties(vk::Format::eD32SfloatS8Uint);

    bool support_d24u8 = static_cast<bool>(d24u8_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);
    bool support_d32u8 = static_cast<bool>(d32u8_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);

    for (const auto &format : surface_formats) {
        // actually we don't care that much because we will just be copying what the game rendered
        // Prefer RGBA8 because the FSR storage-image shader has an rgba8 format qualifier.
        if (format.format == vk::Format::eR8G8B8A8Unorm
            && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
            surface_format = format;
            surface_format_found = true;
            break;
        }

        // Keep BGRA8 as a fallback for devices without an RGBA8 surface format.
        if (!surface_format_found && format.format == vk::Format::eB8G8R8A8Unorm
            && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
            surface_format = format;
            surface_format_found = true;
        }
    }
    if (!surface_format_found)
        surface_format = surface_formats[0];

    if (support_d32u8) {
        LOG_INFO_ONCE("Your device support high deep stencil quality");
        state.deep_stencil_use = vk::Format::eD32SfloatS8Uint;
    } else if (support_d24u8) {
        state.deep_stencil_use = vk::Format::eD24UnormS8Uint;
    } else {
        LOG_WARN_ONCE("Your device doesn't support standard deep stencil ");
        // vk::Format::eD16UnormS8Uint didn't support in Android
        state.deep_stencil_use = vk::Format::eD16Unorm;
    }
    constexpr vk::FormatFeatureFlags blit = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst;
    state.can_scale_depth = (state.physical_device.getFormatProperties(state.deep_stencil_use).optimalTilingFeatures & blit) == blit;
    if (!state.can_scale_depth)
        LOG_WARN_ONCE("The GPU can't scale depth and stencil, so they are not stored to memory with another resolution");

    // preferred order : mailbox > fifo_relaxed > fifo > whatever
    // the only drawback for mailbox is that it draws more power, so maybe on a portable device use something else
    // this one should always be available
    present_mode = vk::PresentModeKHR::eImmediate;
    if (state.is_adreno_stock) {
        // Stock Adreno drivers (notably Adreno 610/685) can stay at ~100% GPU
        // with mailbox and freeze the device. FIFO is guaranteed by the Vulkan
        // spec and throttles presentation to the display refresh rate.
        present_mode = vk::PresentModeKHR::eFifo;
    } else {
        const auto present_modes = state.physical_device.getSurfacePresentModesKHR(surface);
        for (const auto &mode : present_modes) {
            if (mode == vk::PresentModeKHR::eMailbox) {
                present_mode = mode;
                break;
            }

            if (mode == vk::PresentModeKHR::eFifoRelaxed) {
                present_mode = mode;
            }
            if (present_mode == vk::PresentModeKHR::eFifoRelaxed)
                continue;

            if (mode == vk::PresentModeKHR::eFifo) {
                present_mode = mode;
            }
        }
    }
    LOG_INFO("Present mode: {}", vk::to_string(present_mode));

    create_render_pass();

    // The swapchain can only be created later if the window can't show anything yet. The filter needs a size until then,
    // it is created again if the swapchain ends up with more images.
    swapchain_size = 2;
    create_swapchain();

    // these functions do not need to be called when the swapchain is resized
    create_surface_image();

    filter = std::make_unique<BilinearScreenFilter>(*this);
    filter->init();
    composition_background = std::make_unique<BilinearScreenFilter>(*this);
    composition_background->init();
    composition_foreground = std::make_unique<BilinearScreenFilter>(*this, true);
    composition_foreground->init();

    return true;
}

void ScreenRenderer::create_swapchain() {
    const vk::Result capabilities_result = state.physical_device.getSurfaceCapabilitiesKHR(surface, &surface_capabilities);
    if (capabilities_result != vk::Result::eSuccess) {
        // It can work again later, try with the next frame
        LOG_WARN("Failed to get the surface capabilities. Error: {}", vk::to_string(capabilities_result));
        need_rebuild = true;
        need_surface_recreate |= capabilities_result == vk::Result::eErrorSurfaceLostKHR;
        return;
    }

    surface_supports_storage = static_cast<bool>(surface_capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eStorage);

    if (surface_capabilities.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
        extent = surface_capabilities.currentExtent;
    } else {
        auto *frame_host = static_cast<renderer::State &>(state).frame;
        extent.width = std::clamp<uint32_t>(static_cast<uint32_t>(frame_host->drawable_width()), surface_capabilities.minImageExtent.width, surface_capabilities.maxImageExtent.width);
        extent.height = std::clamp<uint32_t>(static_cast<uint32_t>(frame_host->drawable_height()), surface_capabilities.minImageExtent.height, surface_capabilities.maxImageExtent.height);
    }

    if (extent.width == 0 || extent.height == 0)
        return;

    swapchain_size = surface_capabilities.minImageCount + 1;
    if (surface_capabilities.maxImageCount != 0)
        swapchain_size = std::min(swapchain_size, surface_capabilities.maxImageCount);

    // Create Swapchain
    {
        vk::ImageUsageFlags surface_usage = vk::ImageUsageFlagBits::eColorAttachment;
        vk::ImageUsageFlags fsr_flags = vk::ImageUsageFlagBits::eTransferDst;
        if (!state.is_adreno_turnip)
            // workaround for a Turnip driver bug: adding storage flag here breaks the swapchain
            // and fsr works fine without this flag on Adreno
            fsr_flags |= vk::ImageUsageFlagBits::eStorage;

        if (surface_capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eStorage)
            // needed for FSR
            surface_usage |= fsr_flags;

        vk::CompositeAlphaFlagBitsKHR comp_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
        if (!(surface_capabilities.supportedCompositeAlpha & comp_alpha))
            comp_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;

        vk::SwapchainCreateInfoKHR swapchain_info{
            .surface = surface,
            .minImageCount = swapchain_size,
            .imageFormat = surface_format.format,
            .imageColorSpace = surface_format.colorSpace,
            .imageExtent = extent,
            .imageArrayLayers = 1,
            .imageUsage = surface_usage,
            .imageSharingMode = vk::SharingMode::eExclusive,
            .preTransform = vk::SurfaceTransformFlagBitsKHR::eIdentity,
            .compositeAlpha = comp_alpha,
            .presentMode = present_mode,
            .clipped = true,
        };

        swapchain = state.device.createSwapchainKHR(swapchain_info);
    }

    // Get Swapchain Images
    swapchain_images = state.device.getSwapchainImagesKHR(swapchain);
    swapchain_size = swapchain_images.size();

    // Get Image views
    swapchain_views.resize(swapchain_size);
    for (uint32_t i = 0; i < swapchain_size; i++) {
        vk::ImageViewCreateInfo view_info{
            .image = swapchain_images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = surface_format.format,
            .components = vkutil::default_comp_mapping,
            .subresourceRange = vkutil::color_subresource_range
        };

        swapchain_views[i] = state.device.createImageView(view_info);
    }

    swapchain_framebuffers.resize(swapchain_size);
    for (uint32_t i = 0; i < swapchain_size; i++) {
        vk::FramebufferCreateInfo fb_info{
            .renderPass = default_render_pass,
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        fb_info.setAttachments(swapchain_views[i]);

        swapchain_framebuffers[i] = state.device.createFramebuffer(fb_info);
    }

    // there is one for each swapchain image, create_surface_image creates the first ones
    if (!vita_surface.empty() && vita_surface.size() < swapchain_size)
        vita_surface.resize(swapchain_size);

    if (filter) {
        if (command_buffers.size() < swapchain_size) {
            // if the swapchain size increased, we need to reset the filter
            std::string filter_name{ filter->get_name() };
            filter.reset();
            set_filter(filter_name);
            composition_background = std::make_unique<BilinearScreenFilter>(*this);
            composition_background->init();
            composition_foreground = std::make_unique<BilinearScreenFilter>(*this, true);
            composition_foreground->init();
        } else {
            filter->on_resize();
        }
    }

    create_layout_sync();
    vita_surface.resize(swapchain_size);
    background_surface.resize(swapchain_size);
    vita_surface_staging.resize(swapchain_size);
    for (size_t i = swapchain_size; i < composition_framebuffers.size(); ++i)
        if (composition_framebuffers[i])
            state.device.destroy(composition_framebuffers[i]);
    composition_framebuffers.resize(swapchain_size);
    composition_images.resize(swapchain_size);
}

void ScreenRenderer::destroy_swapchain() {
    for (vk::Framebuffer framebuffer : swapchain_framebuffers)
        state.device.destroy(framebuffer);
    swapchain_framebuffers.clear();

    for (vk::ImageView view : swapchain_views)
        state.device.destroy(view);
    swapchain_views.clear();

    if (swapchain) {
        state.device.destroySwapchainKHR(swapchain);
        swapchain = nullptr;
    }
}

void ScreenRenderer::cleanup() {
    state.device.waitIdle();

    filter.reset();
    composition_background.reset();
    composition_foreground.reset();

    for (auto fb : composition_framebuffers)
        if (fb)
            state.device.destroy(fb);
    composition_framebuffers.clear();
    composition_images.clear();
    background_surface.clear();
    state.device.destroy(composition_render_pass);
    composition_render_pass = nullptr;

    for (auto &img : vita_surface)
        img.destroy();
    vita_surface.clear();

    vita_surface_staging.clear();

    for (vk::Framebuffer fb : swapchain_framebuffers)
        state.device.destroy(fb);
    swapchain_framebuffers.clear();

    state.device.destroy(default_render_pass);
    default_render_pass = nullptr;
    state.device.destroy(post_filter_render_pass);
    post_filter_render_pass = nullptr;

#ifdef __ANDROID__
    state.device.destroy(stock_adreno_pass);
    stock_adreno_pass = nullptr;
#endif

    for (vk::ImageView view : swapchain_views)
        state.device.destroy(view);
    swapchain_views.clear();

    state.device.destroy(swapchain);
    swapchain = nullptr;

    // there are none if the swapchain was never created
    for (vk::Fence fence : fences)
        state.device.destroy(fence);
    for (vk::Semaphore semaphore : image_acquired_semaphores)
        state.device.destroy(semaphore);
    for (vk::Semaphore semaphore : image_ready_semaphores)
        state.device.destroy(semaphore);
    fences.clear();
    image_acquired_semaphores.clear();
    image_ready_semaphores.clear();

    command_buffers.clear();

    destroy_surface();
}

void ScreenRenderer::compose(vk::ImageView background, const Viewport &background_viewport,
    vk::ImageView foreground, vk::ImageLayout foreground_layout, const Viewport &foreground_viewport, float foreground_alpha) {
    const uint32_t idx = swapchain_image_idx;
    const uint32_t width = foreground ? foreground_viewport.width : background_viewport.width;
    const uint32_t height = foreground ? foreground_viewport.height : background_viewport.height;
    auto &image = composition_images[idx];
    if (!image.image || image.width != width || image.height != height) {
        if (composition_framebuffers[idx])
            state.device.destroy(composition_framebuffers[idx]);
        image.destroy();
        image = vkutil::Image(width, height, surface_format.format);
        image.init_image(vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        vk::FramebufferCreateInfo info{
            .renderPass = composition_render_pass,
            .width = width,
            .height = height,
            .layers = 1
        };
        info.setAttachments(image.view);
        composition_framebuffers[idx] = state.device.createFramebuffer(info);
    }

    composition_extent = vk::Extent2D{ width, height };
    composing = true;
    composition_foreground->set_global_alpha(foreground_alpha);
    composition_background->render(true, background, vk::ImageLayout::eShaderReadOnlyOptimal, background_viewport);
    if (foreground)
        composition_foreground->render(true, foreground, foreground_layout, foreground_viewport);

    const vk::MemoryBarrier vertex_barrier{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eVertexAttributeRead
    };
    current_cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexInput,
        {}, vertex_barrier, {}, {});

    image.transition_to_discard(current_cmd_buffer, vkutil::ImageLayout::ColorAttachment);
    vk::RenderPassBeginInfo pass_info{
        .renderPass = composition_render_pass,
        .framebuffer = composition_framebuffers[idx],
        .renderArea = { .offset = { 0, 0 }, .extent = composition_extent }
    };
    vk::ClearValue clear_color{ .color = { std::array<float, 4>{ 0.f, 0.f, 0.f, 1.f } } };
    pass_info.setClearValues(clear_color);
    current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);
    composition_background->render(false, background, vk::ImageLayout::eShaderReadOnlyOptimal, background_viewport);
    // Apply the AppMgr global alpha to the foreground plane's per-pixel alpha.
    if (foreground)
        composition_foreground->render(false, foreground, foreground_layout, foreground_viewport);
    current_cmd_buffer.endRenderPass();
    composing = false;
    image.transition_to(current_cmd_buffer, vkutil::ImageLayout::SampledImage);

    const Viewport composed_viewport{
        .offset_x = 0, .offset_y = 0, .width = width, .height = height, .texture_width = width, .texture_height = height
    };
    render(image.view, vk::ImageLayout::eShaderReadOnlyOptimal, composed_viewport);
}

void ScreenRenderer::destroy_surface() {
    const auto *frame_host = static_cast<renderer::State &>(state).frame;
    if (const auto *provider = frame_host->vulkan_surface_provider())
        provider->destroy_surface(static_cast<VkInstance>(state.instance), static_cast<VkSurfaceKHR>(surface));
    else
        state.instance.destroySurfaceKHR(surface);
    surface = nullptr;
}

static constexpr uint64_t next_image_timeout = std::numeric_limits<uint64_t>::max();

bool ScreenRenderer::acquire_swapchain_image() {
    if (!window_has_drawable_size(state)) {
        need_rebuild = true;
        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    vk::Result acquire_result = vk::Result::eErrorOutOfDateKHR;

    if (!ensure_swapchain()) {
        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    // the swapchain can have fewer images than with the last frame
    current_frame++;
    if (current_frame > static_cast<int>(swapchain_size))
        current_frame = 0;

    if (swapchain)
        acquire_result = state.device.acquireNextImageKHR(swapchain,
            next_image_timeout, image_acquired_semaphores[current_frame], vk::Fence(), &swapchain_image_idx);

    const bool has_acquired_image = acquire_result == vk::Result::eSuccess || acquire_result == vk::Result::eSuboptimalKHR;
    if (!has_acquired_image) {
        if (acquire_result == vk::Result::eTimeout || acquire_result == vk::Result::eNotReady) {
            current_cmd_buffer = nullptr;
            swapchain_image_idx = 0xDEADBEAF;
            return false;
        }
        if (acquire_result == vk::Result::eErrorOutOfDateKHR
            || acquire_result == vk::Result::eErrorSurfaceLostKHR) {
            need_rebuild = true;
            need_surface_recreate = acquire_result == vk::Result::eErrorSurfaceLostKHR;
        } else {
            if (acquire_result == vk::Result::eErrorDeviceLost)
                state.report_device_lost("acquireNextImageKHR");
            LOG_WARN("Failed to get next image. Error: {}", vk::to_string(acquire_result));
        }

        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    if (acquire_result == vk::Result::eSuboptimalKHR)
        need_rebuild = !surface_matches_window_size();

    // wait for the previous frame using this image to finish
    auto result = state.wait_for_fences(fences[swapchain_image_idx], next_image_timeout);
    if (result != vk::Result::eSuccess) {
        LOG_ERROR("Could not wait for fences.");
        return false;
    }
    state.device.resetFences(fences[swapchain_image_idx]);

    // begin the render command
    current_cmd_buffer = command_buffers[swapchain_image_idx];
    current_cmd_buffer.reset();

    {
        vk::CommandBufferBeginInfo begin_info{
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
        };
        current_cmd_buffer.begin(begin_info);
    }

    return true;
}

void ScreenRenderer::begin_default_render_pass() {
    vk::RenderPassBeginInfo pass_info{
        .renderPass = default_render_pass,
        .framebuffer = swapchain_framebuffers[swapchain_image_idx],
        .renderArea = {
            .offset = { 0, 0 },
            .extent = extent }
    };
    vk::ClearValue clear_color{
        .color = { std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f } }
    };
    pass_info.setClearValues(clear_color);
    current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);
}

void ScreenRenderer::render(vk::ImageView image_view, vk::ImageLayout layout, const Viewport &viewport) {
    if (swapchain_image_idx == ~0 && !acquire_swapchain_image())
        return;

    // we need to apply the screen filter at the right moment (before or after we start the render pass depending on it)
    filter->render(true, image_view, layout, viewport);

    const auto render_pass = filter->need_post_processing_render_pass() ? post_filter_render_pass : default_render_pass;
    vk::RenderPassBeginInfo pass_info{
        .renderPass = render_pass,
        .framebuffer = swapchain_framebuffers[swapchain_image_idx],
        .renderArea = {
            .offset = { 0, 0 },
            .extent = extent }
    };
    vk::ClearValue clear_color{
        .color = { std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f } }
    };
    pass_info.setClearValues(clear_color);
    current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);

    filter->render(false, image_view, layout, viewport);

#ifdef __ANDROID__
    // stock adreno driver bug
    // if there is too much load on the GPU, it just drops any render pass with ImGui graphics in it....
    // I still don't know exactly why
    // so as a partial fix, render the gui and screen in different render passes
    if (state.is_adreno_stock) {
        current_cmd_buffer.endRenderPass();
        pass_info.renderPass = stock_adreno_pass;
        current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);
    }
#endif
}

void ScreenRenderer::swap_window() {
    if (!current_cmd_buffer) {
        swapchain_image_idx = ~0;
        return;
    }

    // first submit the command buffer
    current_cmd_buffer.endRenderPass();
    current_cmd_buffer.end();
    vk::SubmitInfo submit_info{};
    std::array<vk::Semaphore, 1> wait_semaphores = { image_acquired_semaphores[current_frame] };
    std::array<vk::PipelineStageFlags, 1> dst_masks
        = { vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer };
    submit_info.setWaitSemaphores(wait_semaphores);
    submit_info.setWaitDstStageMask(dst_masks);

    // Presentation may still be waiting on this semaphore after the submit fence signals.
    // Reuse it only when the same swapchain image is acquired again.
    submit_info.setSignalSemaphores(image_ready_semaphores[swapchain_image_idx]);
    submit_info.setCommandBuffers(current_cmd_buffer);

    // then present the surface
    vk::PresentInfoKHR present_info{
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &image_ready_semaphores[swapchain_image_idx],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &swapchain_image_idx,
    };

    vk::Result result;
    try {
        std::lock_guard<std::mutex> lock(state.queue_mutex);
        state.general_queue.submit(submit_info, fences[swapchain_image_idx]);
        result = state.general_queue.presentKHR(&present_info);
    } catch (const vk::DeviceLostError &) {
        state.report_device_lost("presentation queue submit");
        throw;
    }
    if (result == vk::Result::eErrorDeviceLost)
        state.report_device_lost("queue present");
    if (result == vk::Result::eSuboptimalKHR) {
        need_rebuild = !surface_matches_window_size();
    } else if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eErrorSurfaceLostKHR) {
        need_rebuild = true;
        need_surface_recreate = result == vk::Result::eErrorSurfaceLostKHR;
    } else if (result != vk::Result::eSuccess) {
        LOG_ERROR("Could not present KHR.");
        swapchain_image_idx = ~0;
        current_cmd_buffer = nullptr;
        return;
    }

    swapchain_image_idx = ~0;
    current_cmd_buffer = nullptr;
}

void ScreenRenderer::set_filter(const std::string_view &filter) {
    if (this->filter && filter == this->filter->get_name())
        return;

    this->filter.reset();
    if (filter == "FSR") {
        if (surface_format.format != vk::Format::eR8G8B8A8Unorm) {
            // The FSR shaders write to an rgba8 storage image, which must match the swapchain format.
            LOG_WARN("FSR requires an RGBA8 swapchain format, falling back to bilinear filtering.");
            this->filter = std::make_unique<BilinearScreenFilter>(*this);
        } else if (!state.support_fsr || !surface_supports_storage) {
            LOG_WARN("FSR is not supported by the window surface, falling back to bilinear filtering.");
            this->filter = std::make_unique<BilinearScreenFilter>(*this);
        } else
            this->filter = std::make_unique<FSRScreenFilter>(*this);
    } else if (filter == "SMAA")
        this->filter = std::make_unique<SMAAScreenFilter>(*this);
    else if (filter == "FXAA")
        this->filter = std::make_unique<FXAAScreenFilter>(*this);
    else if (filter == "Bicubic")
        this->filter = std::make_unique<BicubicScreenFilter>(*this);
    else if (filter == "Nearest")
        this->filter = std::make_unique<NearestScreenFilter>(*this);
    else
        this->filter = std::make_unique<BilinearScreenFilter>(*this);

    this->filter->init();
}

void ScreenRenderer::create_layout_sync() {
    if (command_buffers.size() >= swapchain_size)
        return;

    const uint32_t previous_size = command_buffers.size();
    const uint32_t to_add = swapchain_size - previous_size;

    vk::CommandBufferAllocateInfo cmd_buffer_info{
        .commandPool = state.general_command_pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = to_add
    };
    auto new_cmd_buffers = state.device.allocateCommandBuffers(cmd_buffer_info);
    command_buffers.insert(command_buffers.end(), new_cmd_buffers.begin(), new_cmd_buffers.end());

    // create fences (in signaled state) and semaphores
    vk::FenceCreateInfo fence_info{
        .flags = vk::FenceCreateFlagBits::eSignaled
    };
    fences.resize(swapchain_size);

    // add one more semaphore for synchronisation reasons
    image_acquired_semaphores.resize(swapchain_size + 1);
    image_ready_semaphores.resize(swapchain_size + 1);
    for (uint32_t i = previous_size; i <= swapchain_size; i++) {
        if (i != swapchain_size)
            fences[i] = state.device.createFence(fence_info);

        image_acquired_semaphores[i] = state.device.createSemaphore({});
        image_ready_semaphores[i] = state.device.createSemaphore({});
    }
}

void ScreenRenderer::create_render_pass() {
    vk::AttachmentDescription color_attachment{
        .format = surface_format.format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::ePresentSrcKHR
    };
    vk::AttachmentReference attachment_ref{
        .attachment = 0,
        .layout = vk::ImageLayout::eColorAttachmentOptimal
    };
    vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics
    };
    subpass.setColorAttachments(attachment_ref);

    vk::SubpassDependency dependency{
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eComputeShader,
        .dstStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlags(),
        // don't forget blending
        .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite
    };

    vk::RenderPassCreateInfo pass_info{};
    pass_info.setAttachments(color_attachment);
    pass_info.setSubpasses(subpass);
    pass_info.setDependencies(dependency);

    default_render_pass = state.device.createRenderPass(pass_info);

    color_attachment.setInitialLayout(vk::ImageLayout::eColorAttachmentOptimal)
        .setFinalLayout(vk::ImageLayout::eColorAttachmentOptimal);
    composition_render_pass = state.device.createRenderPass(pass_info);

    // renderpass after post processing filter
    color_attachment
        .setLoadOp(vk::AttachmentLoadOp::eLoad)
        .setInitialLayout(vk::ImageLayout::eGeneral)
        .setFinalLayout(vk::ImageLayout::ePresentSrcKHR);
    post_filter_render_pass = state.device.createRenderPass(pass_info);

#ifdef __ANDROID__
    if (state.is_adreno_stock) {
        // used to fix an adreno driver bug
        color_attachment.setInitialLayout(vk::ImageLayout::ePresentSrcKHR);
        stock_adreno_pass = state.device.createRenderPass(pass_info);
    }
#endif
}

void ScreenRenderer::create_surface_image() {
    vita_surface.resize(swapchain_size);
}

void ScreenRenderer::ensure_surface_staging_capacity(vk::DeviceSize size) {
    auto &staging = vita_surface_staging[swapchain_image_idx];
    if (staging.buffer && size <= staging.size)
        return;
    // acquire_swapchain_image already waited for this image's fence.
    staging = vkutil::Buffer(std::max<vk::DeviceSize>(size, 1024 * 720 * sizeof(uint32_t)));
    staging.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc);
}

bool ScreenRenderer::ensure_swapchain() {
    if (!window_has_drawable_size(state))
        return false;

    if (!need_rebuild && !need_surface_recreate && swapchain && surface_matches_window_size())
        return true;

    if (!rebuild_swapchain_if_visible()) {
        need_rebuild = true;
        return false;
    }

    need_rebuild = false;
    need_surface_recreate = false;
    return true;
}

bool ScreenRenderer::rebuild_swapchain_if_visible() {
    if (!window_has_drawable_size(state))
        return false;

    state.device.waitIdle();
    destroy_swapchain();

#ifdef __ANDROID__
    if (!create())
        return false;
#else
    if (need_surface_recreate && !create())
        return false;
#endif

    create_swapchain();
    return static_cast<bool>(swapchain);
}

bool ScreenRenderer::surface_matches_window_size() {
    auto *frame_host = static_cast<renderer::State &>(state).frame;
    if (frame_host->drawable_width() == 0 || frame_host->drawable_height() == 0)
        return true;

    return extent.width == static_cast<uint32_t>(frame_host->drawable_width())
        && extent.height == static_cast<uint32_t>(frame_host->drawable_height());
}

} // namespace renderer::vulkan

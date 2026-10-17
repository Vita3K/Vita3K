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

#ifdef __ANDROID__
// must be first
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#endif

#include <renderer/functions.h>
#include <renderer/types.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>

#include <config/state.h>
#include <config/version.h>
#include <display/state.h>
#include <mem/functions.h>
#include <shader/spirv_recompiler.h>
#include <util/align.h>
#include <util/android_driver.h>
#include <util/log.h>
#include <util/warning.h>
#include <vkutil/vkutil.h>

#include <overlay/display_manager.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>
#include <unordered_set>
#include <vector>

#ifdef __APPLE__
#include <MoltenVK/mvk_vulkan.h>
#endif

#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <util/float_to_half.h>

#ifdef USE_ADRENO_TOOLS
#include <adrenotools/bcenabler.h>
#include <adrenotools/driver.h>
#endif

#include <android/hardware_buffer.h>

typedef struct native_handle {
    int version; /* sizeof(native_handle_t) */
    int numFds; /* number of file-descriptors at &data[0] */
    int numInts; /* number of ints at &data[numFds] */
    DISABLE_CLANG_WARNING_BEGIN("-Wzero-length-array")
    int data[0]; /* numFds + numInts ints */
    DISABLE_CLANG_WARNING_END
} native_handle_t;

typedef const native_handle_t *buffer_handle_t;
// this function is exported by libandroid.so but not defined in the header
const native_handle_t *(*_AHardwareBuffer_getNativeHandle)(const AHardwareBuffer *buffer);

// functions defined in hardware_buffer.h that are dynamically load
decltype(AHardwareBuffer_allocate) *_AHardwareBuffer_allocate;
decltype(AHardwareBuffer_lock) *_AHardwareBuffer_lock;
decltype(AHardwareBuffer_unlock) *_AHardwareBuffer_unlock;
decltype(AHardwareBuffer_release) *_AHardwareBuffer_release;
#endif

#ifdef __APPLE__
static vk::InstanceCreateFlags configure_portability_enumeration(std::vector<const char *> &extensions, bool supported) {
    std::erase_if(extensions, [](const char *name) {
        return std::string_view(name) == vk::KHRPortabilityEnumerationExtensionName;
    });
    if (!supported)
        return {};

    extensions.push_back(vk::KHRPortabilityEnumerationExtensionName);
    return vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
}
#endif

static void debug_log_message(std::string_view msg) {
    static const char *ignored_errors[] = {
        "VUID-vkCmdDrawIndexed-None-02721", // using r8g8b8a8 with non-multiple of 4 stride
        "VUID-VkImageViewCreateInfo-usage-02275", // srgb does not support the storage format
        "VUID-VkImageCreateInfo-imageCreateMaxMipLevels-02251", // srgb does not support the storage format
        "VUID-vkCmdPipelineBarrier-pDependencies-02285", // shader write -> vertex input read self-dependency, wrong error
        "VUID-vkCmdDrawIndexed-None-09003", // reading from color attachment, works on most GPUs with a general layout
        "VUID-vkCmdDrawIndexed-None-06538", // reading from color attachment
        "VUID-vkCmdDrawIndexed-None-09000", // reading from color attachment
        "VKDBGUTILWARN003", // Some Adreno warning
        "VK_FORMAT_BC", // BCn patch
        "VUID-vkCmdCopyBufferToImage-dstImage-01997" // BCn patch
    };

    bool log_error = true;
    for (auto ignored_error : ignored_errors) {
        if (msg.contains(ignored_error)) {
            log_error = false;
            break;
        }
    }

    if (log_error)
        LOG_ERROR("Validation layer: {}", msg);
}

static vk::DebugUtilsMessengerEXT debug_messenger;
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_util_callback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT message_severity,
    vk::DebugUtilsMessageTypeFlagsEXT message_type,
    const vk::DebugUtilsMessengerCallbackDataEXT *callback_data,
    void *pUserData) {
    if (message_severity >= vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning
        // for now we are not interested by performance warnings
        && (message_type & ~vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance)) {
        debug_log_message(callback_data->pMessage);
    }
    return VK_FALSE;
}

static vk::DebugReportCallbackEXT debug_report;
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_report_callback(
    vk::DebugReportFlagsEXT flags,
    vk::DebugReportObjectTypeEXT objectType,
    uint64_t object,
    size_t location,
    int32_t messageCode,
    const char *layerPrefix,
    const char *message,
    void *pUserData) {
    std::string msg = fmt::format(
        "Validation layer: Vk{}:{}[0x{:X}]:I{}:L{}: {}",
        layerPrefix,
        vk::to_string(objectType),
        object,
        messageCode,
        location,
        message);

    debug_log_message(msg);

    return VK_FALSE;
}

const static std::vector<const char *> required_device_extensions = {
    vk::KHRSwapchainExtensionName,
    // needed in order to use storage buffers
    vk::KHRStorageBufferStorageClassExtensionName,
    // needed in order to use negative viewport height
    vk::KHRMaintenance1ExtensionName
};

namespace renderer::vulkan {

#if defined(__ANDROID__) && defined(USE_ADRENO_TOOLS)
// need to avoid patching bcn per custom driver more than once
static bool patch_bcn_once(void *function_to_patch) {
    static std::unordered_set<void *> patched_functions;

    if (patched_functions.find(function_to_patch) != patched_functions.end()) {
        LOG_INFO("BCeNabler patch already applied");
        return true;
    }

    if (!adrenotools_patch_bcn(function_to_patch))
        return false;

    patched_functions.insert(function_to_patch);
    return true;
}

static bool detect_patch_bcn(bool *support_dxt) {
    // some Adreno GPUs support BCn textures even though they say they don't
    // and we might need to patch a function for it to work

    // create an instance to get the patch address
    vk::ApplicationInfo application_info{
        .apiVersion = VK_API_VERSION_1_0
    };
    vk::InstanceCreateInfo instance_info{
        .pApplicationInfo = &application_info
    };

    vk::UniqueInstance instance = vk::createInstanceUnique(instance_info);
    // we need these 2 functions for the following part of the code
    VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkEnumeratePhysicalDevices"));
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkGetPhysicalDeviceProperties"));
    VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkDestroyInstance"));

    // assume there is only one gpu
    vk::PhysicalDevice gpu = instance->enumeratePhysicalDevices().front();
    vk::PhysicalDeviceProperties properties = gpu.getProperties();

    const auto type = adrenotools_get_bcn_type(VK_VERSION_MAJOR(properties.driverVersion), VK_VERSION_MINOR(properties.driverVersion), properties.vendorID);
    if (type == ADRENOTOOLS_BCN_PATCH) {
        void *function_to_patch = reinterpret_cast<void *>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkGetPhysicalDeviceFormatProperties"));
        if (patch_bcn_once(function_to_patch)) {
            LOG_INFO("Applied BCeNabler patch");
        } else {
            LOG_INFO("Failed to apply BCeNabler");
            return false;
        }
        *support_dxt = true;
    } else if (type == ADRENOTOOLS_BCN_BLOB) {
        LOG_INFO("BCeNabler skipped, blob BCN support is present");
        *support_dxt = true;
    }

    return true;
}
#endif

#if defined(__linux__) && !defined(__ANDROID__)
static bool has_instance_extension(const std::vector<vk::ExtensionProperties> &available_extensions, const std::string_view target_name) {
    return std::ranges::find_if(available_extensions, [&](const vk::ExtensionProperties &ext) {
        return std::string_view(ext.extensionName.data()) == target_name;
    }) != available_extensions.end();
}

static bool select_linux_surface_extension(VKState &vk_state, const renderer::DisplayHandle &display_handle, std::vector<const char *> &instance_extensions) {
    const auto available_extensions = vk::enumerateInstanceExtensionProperties();

#if defined(HAVE_WAYLAND)
    if (std::holds_alternative<renderer::WaylandDisplayHandle>(display_handle)) {
        if (!has_instance_extension(available_extensions, vk::KHRWaylandSurfaceExtensionName)) {
            LOG_ERROR("Could not find Vulkan instance extension {}", vk::KHRWaylandSurfaceExtensionName);
            return false;
        }
        vk_state.linux_surface_type = LinuxSurfaceType::Wayland;
        instance_extensions.push_back(vk::KHRWaylandSurfaceExtensionName);
        return true;
    }
#endif

#if defined(HAVE_X11)
    if (const auto *x11 = std::get_if<renderer::X11DisplayHandle>(&display_handle)) {
        if (has_instance_extension(available_extensions, vk::KHRXlibSurfaceExtensionName)) {
            vk_state.linux_surface_type = LinuxSurfaceType::Xlib;
            instance_extensions.push_back(vk::KHRXlibSurfaceExtensionName);
            return true;
        }
#if defined(VK_USE_PLATFORM_XCB_KHR)
        if (x11->connection && has_instance_extension(available_extensions, "VK_KHR_xcb_surface")) {
            vk_state.linux_surface_type = LinuxSurfaceType::Xcb;
            instance_extensions.push_back("VK_KHR_xcb_surface");
            LOG_INFO("Falling back to XCB Vulkan surface extension");
            return true;
        }
#endif
        LOG_ERROR("Could not find a supported Vulkan surface extension for X11 (tried xlib then xcb)");
        return false;
    }
#endif

    LOG_ERROR("Unsupported display handle on Linux");
    return false;
}
#endif

static bool device_is_compatible(const vk::PhysicalDevice &device) {
    const std::vector<vk::ExtensionProperties> available_extensions = device.enumerateDeviceExtensionProperties();

    std::set<std::string> required_extensions(required_device_extensions.begin(), required_device_extensions.end());
    for (const auto &extension : available_extensions)
        required_extensions.erase(extension.extensionName);

    return required_extensions.empty();
}

static bool select_queues(VKState &vk_state,
    std::vector<vk::DeviceQueueCreateInfo> &queue_infos, std::vector<std::vector<float>> &queue_priorities) {
    // TODO: Better queue allocation.

    /**
     * Here's the idea:
     *  - Dedicated queues to a task (e.g. with only graphics bit set) are faster.
     *  - Queues that appear first in the list are faster.
     *  - We really just need a queue for Graphics and Transfer right now afaik.
     *  - Multiple queues families can do the same thing.
     *  - Multiple different queues should be chosen if available.
     * The current algorithm only picks the first one it finds, a new algorithm should be made that takes everything into account.
     */

    bool found_graphics = false, found_transfer = false;

    for (uint32_t i = 0; i < vk_state.physical_device_queue_families.size(); i++) {
        const auto &queue_family = vk_state.physical_device_queue_families[i];

        // MoltenVK does not accept nullptr a pPriorities for some reason.
        std::vector<float> &priorities = queue_priorities.emplace_back(queue_family.queueCount, 1.0f);

        // Only one DeviceQueueCreateInfo should be created per family.
        if (!found_graphics && (queue_family.queueFlags & vk::QueueFlagBits::eGraphics)
#ifndef __ANDROID__
            && (queue_family.queueFlags & vk::QueueFlagBits::eTransfer)
#endif
            && vk_state.physical_device.getSurfaceSupportKHR(i, vk_state.screen_renderer.surface)) {
            vk::DeviceQueueCreateInfo queue_create_info{
                .queueFamilyIndex = i,
                .queueCount = queue_family.queueCount,
                .pQueuePriorities = priorities.data()
            };
            queue_infos.emplace_back(std::move(queue_create_info));
            vk_state.general_family_index = i;
            vk_state.transfer_family_index = i;
            found_graphics = true;
            found_transfer = true;
        }
        // for now use the same queue for graphics and transfer, to be improved on later
        /* else if (!found_transfer && queue_family.queueFlags&vk::QueueFlagBits::eTransfer) {
            vk::DeviceQueueCreateInfo queue_create_info{
                .queueFamilyIndex = i,
                .queueCount = queue_family.queueCount,
                .pQueuePriorities = priorities.data()
            };
            queue_infos.emplace_back(std::move(queue_create_info));
            vk_state.transfer_family_index = i;
            found_transfer = true;
        }
        */

        if (found_graphics && found_transfer)
            break;
    }

    return found_graphics && found_transfer;
}

// Adapted from https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/master/includes/functions.php
static std::string get_driver_version(uint32_t vendor_id, uint32_t version_raw) {
    // NVIDIA
    if (vendor_id == 4318)
        return fmt::format("{}.{}.{}.{}", (version_raw >> 22) & 0x3ff, (version_raw >> 14) & 0x0ff, (version_raw >> 6) & 0x0ff, version_raw & 0x003f);

#ifdef _WIN32
    // Intel drivers on Windows
    if (vendor_id == 0x8086)
        return fmt::format("{}.{}", version_raw >> 14, version_raw & 0x3fff);
#endif

    // Use Vulkan version conventions if vendor mapping is not available
    return fmt::format("{}.{}.{}", (version_raw >> 22) & 0x3ff, (version_raw >> 12) & 0x3ff, version_raw & 0xfff);
}

bool create(std::unique_ptr<renderer::State> &state, const Config &config) {
    auto &vk_state = dynamic_cast<VKState &>(*state);

    return vk_state.create(state, config);
}

VKState::VKState(int gpu_idx)
    : gpu_idx(gpu_idx)
    , surface_cache(*this)
    , pipeline_cache(*this)
    , texture_cache(*this)
    , screen_renderer(*this)
    , buffer_trapping(*this) {
}

bool VKState::init() {
    shader_version = fmt::format("v{}", shader::CURRENT_VERSION);
    features.use_mask_bit = true;
    return true;
}

bool VKState::create(std::unique_ptr<renderer::State> &state, const Config &config) {
#ifdef __ANDROID__
    const bool custom_driver_requested = !config.current_config.custom_driver_name.empty();
#endif

    // Create Instance
    {
#if defined(__ANDROID__) && defined(USE_ADRENO_TOOLS)
        PFN_vkGetInstanceProcAddr vk_get_instance_proc_addr = android_driver::resolve_vk_get_instance_proc_addr(config.current_config.custom_driver_name);
        if (!vk_get_instance_proc_addr)
            return false;

        VULKAN_HPP_DEFAULT_DISPATCHER.init(vk_get_instance_proc_addr);

        if (!detect_patch_bcn(&texture_cache.support_dxt))
            return false;
#else
        VULKAN_HPP_DEFAULT_DISPATCHER.init();
#endif

        vk::ApplicationInfo app_info{
            .pApplicationName = app_name, // App Name
            .applicationVersion = VK_MAKE_API_VERSION(0, 0, 0, 1), // App Version
            .pEngineName = org_name, // Engine Name, using org instead.
            .engineVersion = VK_MAKE_API_VERSION(0, 0, 0, 1), // Engine Version
            .apiVersion = VK_API_VERSION_1_0
        };

        std::vector<const char *> instance_extensions;
        instance_extensions.reserve(8);
        auto *frame_host = this->renderer::State::frame;
        if (const auto *provider = frame_host->vulkan_surface_provider()) {
            instance_extensions = provider->instance_extensions();
            if (instance_extensions.empty()) {
                LOG_ERROR("The window gave no Vulkan instance extensions for its surface");
                return false;
            }
        } else {
            instance_extensions.push_back(vk::KHRSurfaceExtensionName);
#ifdef _WIN32
            instance_extensions.push_back(vk::KHRWin32SurfaceExtensionName);
#elif defined(__APPLE__)
            instance_extensions.push_back(vk::EXTMetalSurfaceExtensionName);
#elif !defined(__ANDROID__)
            if (!select_linux_surface_extension(*this, frame_host->handle(), instance_extensions))
                return false;
#endif
        }

        const std::set<std::string> optional_instance_extensions = {
            vk::KHRGetPhysicalDeviceProperties2ExtensionName,
            vk::KHRExternalMemoryCapabilitiesExtensionName,
            vk::KHRDeviceGroupCreationExtensionName,
#ifdef __APPLE__
            vk::KHRPortabilityEnumerationExtensionName,
            vk::EXTLayerSettingsExtensionName,
#endif
        };
        bool has_layer_settings_extension = false;
#ifdef __APPLE__
        bool has_portability_extension = false;
#endif
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties()) {
            auto ite = optional_instance_extensions.find(prop.extensionName);
            if (ite != optional_instance_extensions.end()) {
                instance_extensions.push_back(ite->c_str());
#ifdef __APPLE__
                if (*ite == vk::EXTLayerSettingsExtensionName)
                    has_layer_settings_extension = true;
                if (*ite == vk::KHRPortabilityEnumerationExtensionName)
                    has_portability_extension = true;
#endif
            }
        }

#ifdef __APPLE__
        const auto portability_flags = configure_portability_enumeration(instance_extensions, has_portability_extension);
#endif

        // look if we can use the validation layer
        bool has_validation_layer = false;
        const std::array<const std::string, 2> debug_extensions = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
            VK_EXT_DEBUG_REPORT_EXTENSION_NAME };
        // use a string, not a string view, on some mali devices the memory gets modified
        std::string found_debug_extension;
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties()) {
            const std::string_view extension(prop.extensionName.data());
            for (const auto &debug_ext : debug_extensions) {
                if (debug_ext == extension)
                    found_debug_extension = extension;
            }
        }
        const std::string validation_layer = "VK_LAYER_KHRONOS_validation";
        for (const vk::LayerProperties &layer : vk::enumerateInstanceLayerProperties()) {
            if (std::string_view(layer.layerName.data()) == validation_layer) {
                has_validation_layer = true;
                break;
            }
        }

        std::vector<const char *> instance_layers;
        if (has_validation_layer && !found_debug_extension.empty()) {
            if (config.validation_layer) {
                LOG_INFO("Enabling vulkan validation layers (has a performance impact but allows better error messages)");
                instance_layers.push_back(validation_layer.c_str());
                instance_extensions.push_back(found_debug_extension.data());
            } else {
                LOG_INFO("Disabling Vulkan validation layers (may improve performance but provides limited error messages)");
            }
        }

#ifdef __APPLE__
        const VkBool32 full_image_swizzle = VK_TRUE;
        const VkBool32 resume_lost_device = VK_TRUE;
#ifndef NDEBUG
        const VkBool32 debug = VK_TRUE;
        const int32_t log_level = 4;
#endif
        vk::LayerSettingEXT layer_settings[] = {
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_FULL_IMAGE_VIEW_SWIZZLE", vk::LayerSettingTypeEXT::eBool32, 1,
                &full_image_swizzle },
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_RESUME_LOST_DEVICE", vk::LayerSettingTypeEXT::eBool32, 1,
                &resume_lost_device },
#ifndef NDEBUG
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_DEBUG", vk::LayerSettingTypeEXT::eBool32, 1, &debug },
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_LOG_LEVEL", vk::LayerSettingTypeEXT::eInt32, 1, &log_level },
#endif
        };

        vk::LayerSettingsCreateInfoEXT layer_settings_info = {
            .pNext = nullptr,
            .settingCount = static_cast<uint32_t>(std::size(layer_settings)),
            .pSettings = layer_settings,
        };
        const void *instance_create_pnext = has_layer_settings_extension ? &layer_settings_info : nullptr;
#endif

        vk::InstanceCreateInfo instance_info{
#ifdef __APPLE__
            .pNext = instance_create_pnext,
            .flags = portability_flags,
#endif
            .pApplicationInfo = &app_info,
        };
        instance_info.setPEnabledLayerNames(instance_layers);
        instance_info.setPEnabledExtensionNames(instance_extensions);

        instance = vk::createInstance(instance_info);
        VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);

        if (has_validation_layer && !found_debug_extension.empty() && config.validation_layer) {
            // we support two debugging extensions
            if (found_debug_extension == VK_EXT_DEBUG_UTILS_EXTENSION_NAME) {
                vk::DebugUtilsMessengerCreateInfoEXT debug_info{
                    .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose
                        | vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning | vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
                    .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral
                        | vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation | vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
                    .pfnUserCallback = debug_util_callback
                };
                debug_messenger = instance.createDebugUtilsMessengerEXT(debug_info);

            } else if (found_debug_extension == VK_EXT_DEBUG_REPORT_EXTENSION_NAME) {
                vk::DebugReportCallbackCreateInfoEXT report_info{
                    .flags = vk::DebugReportFlagBitsEXT::eError,
                    .pfnCallback = debug_report_callback
                };
                debug_report = instance.createDebugReportCallbackEXT(report_info);
            }
        }
    }

    // Create Surface
    if (!screen_renderer.create())
        return false;

    // Select Physical Device
    {
        std::vector<vk::PhysicalDevice> physical_devices = instance.enumeratePhysicalDevices();

        if (gpu_idx > 0 && gpu_idx <= physical_devices.size()) {
            // force choose the gpu
            physical_device = physical_devices[gpu_idx - 1];
        } else {
            // choose a suitable gpu
            for (const auto &device : physical_devices) {
                if (!device_is_compatible(device))
                    continue;

                using enum vk::PhysicalDeviceType;
                const auto device_type = device.getProperties().deviceType;
                if (!physical_device)
                    physical_device = device;
                else if (physical_device.getProperties().deviceType != device_type) {
                    if (device_type == eDiscreteGpu || device_type == eIntegratedGpu)
                        physical_device = device;
                }

                // if it is not a discrete gpu, try to find a discrete one
                if (device_type == eDiscreteGpu)
                    break;
            }
        }

        if (!physical_device) {
            LOG_ERROR("Failed to select Vulkan physical device.");
            return false;
        }

        physical_device_properties = physical_device.getProperties();
        physical_device_features = physical_device.getFeatures();
        physical_device_memory = physical_device.getMemoryProperties();
        physical_device_queue_families = physical_device.getQueueFamilyProperties();

        const auto rgba4_features = physical_device.getFormatProperties(vk::Format::eR4G4B4A4UnormPack16).optimalTilingFeatures;
        const auto required_rgba4_features = vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eSampledImageFilterLinear
            | vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eColorAttachmentBlend
            | vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst;
        const auto rgba4_usages = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst
            | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment;
        vk::ImageFormatProperties rgba4_properties;
        const auto rgba4_result = physical_device.getImageFormatProperties(vk::Format::eR4G4B4A4UnormPack16,
            vk::ImageType::e2D, vk::ImageTiling::eOptimal, rgba4_usages, {}, &rgba4_properties);
        if (rgba4_result != vk::Result::eSuccess && rgba4_result != vk::Result::eErrorFormatNotSupported) {
            LOG_ERROR("Failed to query RGBA4444 surface support: {}", vk::to_string(rgba4_result));
            return false;
        }
        support_native_rgba4_surface = rgba4_result == vk::Result::eSuccess
            && (rgba4_features & required_rgba4_features) == required_rgba4_features;
        LOG_INFO("Vulkan RGBA4444 optimal tiling features: {}; surface usage query: {}",
            vk::to_string(rgba4_features), vk::to_string(rgba4_result));

#ifdef __ANDROID__
        if (custom_driver_requested) {
            if (android_driver::is_custom_driver_loaded(
                    config.current_config.custom_driver_name,
                    physical_device_properties.vendorID,
                    physical_device_properties.driverVersion,
                    physical_device_properties.deviceName.data()))
                LOG_INFO("Custom Adreno driver {} injected successfully", config.current_config.custom_driver_name);
            else
                LOG_WARN("Custom Adreno driver {} fell back to the system Vulkan loader", config.current_config.custom_driver_name);
        }
#endif

        LOG_INFO("Vulkan device: {}", physical_device_properties.deviceName.data());
        LOG_INFO("Driver version: {}", get_driver_version(physical_device_properties.vendorID, physical_device_properties.driverVersion));
    }

#ifdef __ANDROID__
    if (support_custom_drivers()) {
        // First I was looking for "Turnip" in the device name, however some turnip driver do not have it in their name for whatever reason....
        // so as a ugly workaround, say it is a turnip driver if the major driver version is less than 100
        uint32_t major_driver_version = physical_device_properties.driverVersion >> 22;
        is_adreno_stock = major_driver_version >= 100;
        is_adreno_turnip = major_driver_version < 100;
    }
#endif

    bool support_dedicated_allocations = false;
    // Create Device
    {
        std::vector<vk::DeviceQueueCreateInfo> queue_infos;
        std::vector<std::vector<float>> queue_priorities;
        if (!select_queues(*this, queue_infos, queue_priorities)) {
            LOG_ERROR("Failed to select proper Vulkan queues. This is likely a bug.");
            return false;
        }

        if (!physical_device.getSurfaceSupportKHR(
                general_family_index, screen_renderer.surface)) {
            LOG_ERROR("Failed to select a Vulkan queue that supports presentation. This is likely a bug.");
            return false;
        }

        // use these features (because they are used by the vita GPU) if they are available
        vk::PhysicalDeviceFeatures enabled_features{
            .independentBlend = physical_device_features.independentBlend,
            .fillModeNonSolid = physical_device_features.fillModeNonSolid,
            .wideLines = physical_device_features.wideLines,
            .samplerAnisotropy = physical_device_features.samplerAnisotropy,
            .occlusionQueryPrecise = physical_device_features.occlusionQueryPrecise,
            .fragmentStoresAndAtomics = physical_device_features.fragmentStoresAndAtomics,
            .shaderStorageImageExtendedFormats = physical_device_features.shaderStorageImageExtendedFormats,
            .shaderInt16 = physical_device_features.shaderInt16,
        };

        // look for optional extensions
        std::vector<const char *> device_extensions(required_device_extensions);
        bool temp_bool;
        bool support_get_memory_requirements2 = false;
        bool support_global_priority = false;
        bool support_buffer_device_address = false;
        bool support_external_memory = false;
        bool support_shader_interlock = false;
        bool support_image_view_usage = false;
        bool support_depth_clip_enable = false;
        bool support_depth_range_unrestricted = false;
        bool support_depth_clamp_zero_one = false;
        bool support_float_controls = false;
        std::map<std::string_view, bool *> optional_extensions = {
            // can be used by vma to improve performance
            { vk::KHRGetMemoryRequirements2ExtensionName, &support_get_memory_requirements2 },
            { vk::KHRDedicatedAllocationExtensionName, &support_dedicated_allocations },
            // used to tell the driver this application is high priority
            { vk::EXTGlobalPriorityExtensionName, &support_global_priority },
            // can be used to specify which format will be used by mutable images
            { vk::KHRImageFormatListExtensionName, &surface_cache.support_image_format_specifier },
            // allows sRGB views to exclude storage usage inherited from UNORM images
            { vk::KHRMaintenance2ExtensionName, &support_image_view_usage },
            { vk::KHRExternalMemoryExtensionName, &temp_bool },
            { vk::KHRDeviceGroupExtensionName, &temp_bool },
            // can host memory directly be used for gxm memory
            { vk::EXTExternalMemoryHostExtensionName, &support_external_memory },
            // also needed for reading mapped memory in the shader
            { vk::KHRBufferDeviceAddressExtensionName, &support_buffer_device_address },
            // needed for uniform uvec2 arrays not to take twice the size
            { vk::KHRUniformBufferStandardLayoutExtensionName, &support_standard_layout },
            // needed for FSR
            { vk::KHRShaderFloat16Int8ExtensionName, &support_fsr },
            // halves that round as a Vita's do, on any GPU
            { vk::KHRShaderFloatControlsExtensionName, &support_float_controls },
            // used for accurate programmable blending on desktop GPUs
            { vk::EXTFragmentShaderInterlockExtensionName, &support_shader_interlock },
            // Preserve unnormalized floating-point depth without clipping or clamping.
            { vk::EXTDepthClipEnableExtensionName, &support_depth_clip_enable },
            { vk::EXTDepthRangeUnrestrictedExtensionName, &support_depth_range_unrestricted },
            { vk::EXTDepthClampZeroOneExtensionName, &support_depth_clamp_zero_one },
            { vk::KHRDepthClampZeroOneExtensionName, &support_depth_clamp_zero_one },
#ifdef __APPLE__
            // Needed to create the MoltenVK device
            { vk::KHRPortabilitySubsetExtensionName, &temp_bool },
#endif
            // used for coherent framebuffer fetch
            { VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME, &support_rasterized_order_access },
#ifdef __ANDROID__
            // dependencies of VK_ANDROID_external_memory_android_hardware_buffer
            { VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, &temp_bool },
            { VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME, &temp_bool },
            { VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, &temp_bool },
            // used for memory trapping in android
            { VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME, &support_android_buffer_import },
            { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, &support_unix_fd_import },
#endif
        };

        if (config.validation_layer)
            optional_extensions.emplace(vk::NVDeviceDiagnosticCheckpointsExtensionName, &support_gpu_checkpoints);

        for (const vk::ExtensionProperties &ext : physical_device.enumerateDeviceExtensionProperties()) {
            auto it = optional_extensions.find(ext.extensionName.data());
            if (it != optional_extensions.end()) {
                // this extension is available on the GPU
                *it->second = true;
                device_extensions.push_back(it->first.data());
            }
        }

        if (support_dedicated_allocations && !support_get_memory_requirements2) {
            LOG_WARN("Disabling Vulkan dedicated allocations: VK_KHR_get_memory_requirements2 is unavailable");
            support_dedicated_allocations = false;
            std::erase_if(device_extensions, [](const char *name) {
                return std::string_view(name) == vk::KHRDedicatedAllocationExtensionName;
            });
        }

        support_unclamped_depth = support_depth_clip_enable && support_depth_range_unrestricted && support_depth_clamp_zero_one;
        if (support_unclamped_depth) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceDepthClipEnableFeaturesEXT, vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>();
            support_unclamped_depth = features.get<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>().depthClipEnable
                && features.get<vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>().depthClampZeroOne;
        }
        // Without depthClampZeroOne, depth outside the viewport range is undefined,
        // even with depth clipping disabled and depth_range_unrestricted enabled.
        if (!support_unclamped_depth) {
            std::erase_if(device_extensions, [](const char *name) {
                const std::string_view extension(name);
                return extension == vk::EXTDepthClipEnableExtensionName
                    || extension == vk::EXTDepthRangeUnrestrictedExtensionName
                    || extension == vk::EXTDepthClampZeroOneExtensionName
                    || extension == vk::KHRDepthClampZeroOneExtensionName;
            });
        }

        bool support_memory_mapping = true;
        if (support_buffer_device_address) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceBufferDeviceAddressFeatures>();
            support_buffer_device_address &= static_cast<bool>(features.get<vk::PhysicalDeviceBufferDeviceAddressFeatures>().bufferDeviceAddress);
        }
        support_memory_mapping &= support_buffer_device_address;

        if (support_standard_layout) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>();
            support_standard_layout &= static_cast<bool>(features.get<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>().uniformBufferStandardLayout);
        }
        support_memory_mapping &= support_standard_layout;

#ifdef __APPLE__
        // we need to make a copy of the vertex buffer for moltenvk, so disable memory mapping
        support_memory_mapping = false;
#endif

#ifdef __ANDROID__
        support_android_buffer_import &= SDL_GetAndroidSDKVersion() >= 26;
        support_unix_fd_import &= SDL_GetAndroidSDKVersion() >= 26;
#endif

        // Find which memory mapping methods are supported by the GPU
        supported_mapping_methods_mask = (1 << static_cast<int>(MappingMethod::Disabled));
        if (support_memory_mapping) {
            // No additional check needed for these methods
            mapping_method = MappingMethod::DoubleBuffer;
            supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::DoubleBuffer));
            supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::PageTable));

            if (support_external_memory) {
                // disable this extension on GPUs with an alignment requirement higher than 4096 (should only
                // concern a few intel iGPUs)
                auto props = physical_device.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>();
                support_external_memory = (props.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>().minImportedHostPointerAlignment <= 4096);
            }

            if (support_external_memory)
                supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::ExernalHost));

#ifdef __ANDROID__
            if (support_android_buffer_import || support_unix_fd_import)
                supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::NativeBuffer));
#endif
        }

        if (physical_device_properties.vendorID == 4318) {
            // Nvidia does not allow us to set the device priority higher than normal
            // no need to remove the priority extension
            support_global_priority = false;
        }
        // this is an emulator, tell the system it should have a high priority
        const vk::DeviceQueueGlobalPriorityCreateInfoEXT queue_priority{
            .globalPriority = vk::QueueGlobalPriorityEXT::eHigh
        };
        if (support_global_priority) {
            // add queue_priority to each queue creation info
            for (auto &queue_info : queue_infos) {
                queue_info.pNext = &queue_priority;
            }
        }

        support_fsr &= static_cast<bool>(physical_device_features.shaderInt16);
        if (support_fsr) {
            // double check for FP16 support
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceShaderFloat16Int8Features>();
            support_fsr = static_cast<bool>(props.get<vk::PhysicalDeviceShaderFloat16Int8Features>().shaderFloat16);
        }
        // AMD already rounds halves to nearest without them, and declaring them made a frame 5% slower on a Vega iGPU
        if (support_fsr && support_float_controls && physical_device_properties.vendorID != 0x1002) {
            auto props = physical_device.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceFloatControlsProperties>();
            const auto &float_controls = props.get<vk::PhysicalDeviceFloatControlsProperties>();
            features.f16_float_controls = float_controls.shaderRoundingModeRTEFloat16 && float_controls.shaderDenormPreserveFloat16;
        }
        // shaderFloat16 is only enabled along with FSR. AMD rounds halves to nearest without float controls. Elsewhere,
        // packHalf2x16 may truncate, where a Vita rounds each half to the nearest even.
        features.use_f16_conversion = support_fsr && (features.f16_float_controls || physical_device_properties.vendorID == 0x1002);
        if (features.use_f16_conversion)
            LOG_INFO("Converting halves with OpFConvert{}", features.f16_float_controls ? ", rounding to nearest even with float controls" : "");

        if (support_rasterized_order_access) {
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>();
            support_rasterized_order_access = static_cast<bool>(props.get<vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>().rasterizationOrderColorAttachmentAccess);
            // although both should never be supported at the same time, rasterized order access is far better than shader interlock
            support_shader_interlock = false;
        }

        support_shader_interlock &= static_cast<bool>(physical_device_features.fragmentStoresAndAtomics);
        if (support_shader_interlock && !support_image_view_usage) {
            LOG_WARN("Shader interlock disabled: VK_KHR_maintenance2 is required for separate sRGB attachment and UNORM storage views");
            support_shader_interlock = false;
        }
        if (support_shader_interlock) {
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>();
            support_shader_interlock = static_cast<bool>(props.get<vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>().fragmentShaderSampleInterlock);
            features.support_shader_interlock = support_shader_interlock;
        }
        supports_shader_interlock = support_shader_interlock;

        vk::StructureChain<vk::DeviceCreateInfo,
            vk::PhysicalDeviceBufferDeviceAddressFeatures,
            vk::PhysicalDeviceUniformBufferStandardLayoutFeatures,
            vk::PhysicalDeviceShaderFloat16Int8Features,
            vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT,
            vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT,
            vk::PhysicalDeviceDepthClipEnableFeaturesEXT,
            vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>
            device_info{
                vk::DeviceCreateInfo{
                    .pEnabledFeatures = &enabled_features },
                vk::PhysicalDeviceBufferDeviceAddressFeatures{
                    .bufferDeviceAddress = VK_TRUE },
                vk::PhysicalDeviceUniformBufferStandardLayoutFeatures{
                    .uniformBufferStandardLayout = VK_TRUE },
                vk::PhysicalDeviceShaderFloat16Int8Features{
                    // FSR uses float16
                    .shaderFloat16 = VK_TRUE },
                vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT{
                    .fragmentShaderSampleInterlock = VK_TRUE },
                vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT{
                    .rasterizationOrderColorAttachmentAccess = VK_TRUE },
                vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
                    .depthClipEnable = VK_TRUE },
                vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT{
                    .depthClampZeroOne = VK_TRUE }
            };
        device_info.get().setQueueCreateInfos(queue_infos);
        device_info.get().setPEnabledExtensionNames(device_extensions);

        if (!support_unclamped_depth) {
            device_info.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
            device_info.unlink<vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>();
        }

        if (!support_memory_mapping)
            device_info.unlink<vk::PhysicalDeviceBufferDeviceAddressFeatures>();

        if (!support_standard_layout)
            device_info.unlink<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>();

        if (!support_rasterized_order_access)
            device_info.unlink<vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>();

        if (!support_fsr)
            device_info.unlink<vk::PhysicalDeviceShaderFloat16Int8Features>();

        if (!support_shader_interlock)
            device_info.unlink<vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>();

        try {
            device = physical_device.createDevice(device_info.get());
        } catch (vk::NotPermittedError &) {
            // according to the vk spec, when using a priority higher than medium
            // we can get this error (although I think it will only possibly happen
            // for realtime priority)
            for (auto &queue_info : queue_infos) {
                queue_info.pNext = nullptr;
            }
            device = physical_device.createDevice(device_info.get());
        }
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
        device_lost_reported = false;
        LOG_INFO("Vulkan GPU diagnostic checkpoints: {}", support_gpu_checkpoints ? "enabled (validation requested)" : "unavailable or disabled");
    }

    // Get Queues
    general_queue = device.getQueue(general_family_index, 0);
    transfer_queue = device.getQueue(transfer_family_index, 0);

    // Create Command Pools
    {
        vk::CommandPoolCreateInfo general_pool_info{
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, // Flags
            .queueFamilyIndex = general_family_index // Queue Family Index
        };

        vk::CommandPoolCreateInfo transfer_pool_info{
            .flags = vk::CommandPoolCreateFlagBits::eTransient, // Flags
            .queueFamilyIndex = transfer_family_index // Queue Family Index
        };

        general_command_pool = device.createCommandPool(general_pool_info);
        transfer_command_pool = device.createCommandPool(transfer_pool_info);

        general_pool_info.flags |= vk::CommandPoolCreateFlagBits::eTransient;
        multithread_command_pool = device.createCommandPool(general_pool_info);
    }

    // Allocate Memory for Images and Buffers
    {
        vma::VulkanFunctions vulkan_functions{
            .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
            .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr
        };

        vma::AllocatorCreateInfo allocator_info = {
            // everything vma-related is done on one thread, no need for thread safety
            .flags = vma::AllocatorCreateFlagBits::eExternallySynchronized,
            .physicalDevice = physical_device,
            .device = device,
            .pVulkanFunctions = &vulkan_functions,
            .instance = instance,
            .vulkanApiVersion = VK_API_VERSION_1_0,
        };

        if (support_dedicated_allocations)
            allocator_info.flags |= vma::AllocatorCreateFlagBits::eKhrDedicatedAllocation;

        // if memory mapping is supported
        if (supported_mapping_methods_mask > 1)
            allocator_info.flags |= vma::AllocatorCreateFlagBits::eBufferDeviceAddress;

        allocator = vma::createAllocator(allocator_info);
        vkutil::init(allocator);
    }

    // create the default image and buffer
    {
        default_buffer = vkutil::Buffer(KiB(4));
        default_buffer.init_buffer(vk::BufferUsageFlagBits::eVertexBuffer);

        // create the default image, it must be cleared then transitioned
        default_image = vkutil::Image(1, 1, vk::Format::eR8G8B8A8Unorm);

        default_image.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        vk::CommandBuffer cmd_buffer = vkutil::create_single_time_command(device, general_command_pool);
        default_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        // make it white
        vk::ClearColorValue white{
            .float32 = std::array<float, 4>{ 1.0f, 1.0f, 1.0f, 1.0f }
        };
        cmd_buffer.clearColorImage(default_image.image, vk::ImageLayout::eTransferDstOptimal, white, vkutil::color_subresource_range);
        default_image.transition_to(cmd_buffer, vkutil::ImageLayout::StorageImage);
        default_cube_image = vkutil::Image(1, 1, vk::Format::eR8G8B8A8Unorm);
        const vk::ImageCreateInfo cube_info{
            .flags = vk::ImageCreateFlagBits::eCubeCompatible,
            .imageType = vk::ImageType::e2D,
            .format = default_cube_image.format,
            .extent = { 1, 1, 1 },
            .mipLevels = 1,
            .arrayLayers = 6,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst
        };
        std::tie(default_cube_image.image, default_cube_image.allocation) = allocator.createImage(cube_info, vkutil::vma_auto_alloc);
        const vk::ImageSubresourceRange cube_range{ vk::ImageAspectFlagBits::eColor, 0, 1, 0, 6 };
        const vk::ImageViewCreateInfo cube_view{
            .image = default_cube_image.image,
            .viewType = vk::ImageViewType::eCube,
            .format = default_cube_image.format,
            .subresourceRange = cube_range
        };
        default_cube_image.view = device.createImageView(cube_view);
        default_cube_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, cube_range);
        cmd_buffer.clearColorImage(default_cube_image.image, vk::ImageLayout::eTransferDstOptimal, white, cube_range);
        default_cube_image.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage, cube_range);
        default_raw_image = vkutil::Image(1, 1, vk::Format::eR16G16B16A16Uint);
        default_raw_image.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eInputAttachment | vk::ImageUsageFlagBits::eTransferDst);
        default_raw_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        const vk::ClearColorValue raw_zero{ .uint32 = std::array<uint32_t, 4>{} };
        cmd_buffer.clearColorImage(default_raw_image.image, vk::ImageLayout::eTransferDstOptimal, raw_zero, vkutil::color_subresource_range);
        default_raw_image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
        vkutil::end_single_time_command(device, general_queue, general_command_pool, cmd_buffer);

        // the mask of the render targets that don't need one
        default_mask = vkutil::Image(1, 1, vk::Format::eR8G8B8A8Unorm);
        default_mask.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst);
        {
            vk::CommandBuffer mask_cmd = vkutil::create_single_time_command(device, general_command_pool);
            default_mask.transition_to(mask_cmd, vkutil::ImageLayout::StorageImage);
            vkutil::end_single_time_command(device, general_queue, general_command_pool, mask_cmd);
        }

        // create the default sampler
        vk::SamplerCreateInfo sampler_info{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eRepeat,
            .addressModeV = vk::SamplerAddressMode::eRepeat,
            .addressModeW = vk::SamplerAddressMode::eRepeat,
            .minLod = 0.0f,
            .maxLod = 0.0f,
        };
        default_image.sampler = device.createSampler(sampler_info);
        default_cube_image.sampler = device.createSampler(sampler_info);
    }

    // create the frame objects
    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        FrameObject &frame = frames[i];

        vk::CommandPoolCreateInfo pool_info{
            .queueFamilyIndex = general_family_index
        };

        frame.render_pool = device.createCommandPool(pool_info);
        pool_info.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
        frame.prerender_pool = device.createCommandPool(pool_info);

        frame.destroy_queue.init(device);
    }

    if (!screen_renderer.setup())
        return false;

    init_overlay_font_dirs();

    if (!overlay_renderer.init(*this)) {
        LOG_WARN("Failed to initialize Vulkan overlay renderer, overlays will be disabled");
    }

    support_fsr &= static_cast<bool>(screen_renderer.surface_capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eStorage);
    // The FSR storage shaders write rgba8; BGRA8 swapchain views are not format-compatible.
    support_fsr &= screen_renderer.surface_format.format == vk::Format::eR8G8B8A8Unorm;
    support_fsr &= static_cast<bool>(physical_device.getFormatProperties(screen_renderer.surface_format.format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage);

    return init();
}

vk::Result VKState::wait_for_fences(vk::ArrayProxy<const vk::Fence> fences, uint64_t timeout) {
    try {
        return device.waitForFences(fences, vk::True, timeout);
    } catch (const vk::DeviceLostError &) {
        report_device_lost("waitForFences");
        throw;
    }
}

void VKState::report_device_lost(std::string_view operation) {
    std::lock_guard<std::mutex> lock(queue_mutex);
    if (device_lost_reported)
        return;
    device_lost_reported = true;

    LOG_CRITICAL_SYNC("Vulkan device lost during {}", operation);
    if (!support_gpu_checkpoints) {
        LOG_ERROR_SYNC("Vulkan GPU diagnostic checkpoints are unavailable or disabled");
        return;
    }

    const auto report_queue = [](vk::Queue queue, std::string_view name) {
        const auto checkpoints = queue.getCheckpointDataNV();
        if (checkpoints.empty())
            LOG_ERROR_SYNC("Vulkan GPU checkpoint: queue={}, no checkpoint data reported", name);
        for (const auto &checkpoint : checkpoints) {
            LOG_ERROR_SYNC("Vulkan GPU checkpoint: queue={}, stage={}, pipeline marker={}",
                name, vk::to_string(checkpoint.stage), fmt::ptr(checkpoint.pCheckpointMarker));
        }
    };
    report_queue(general_queue, "graphics");
    if (transfer_queue != general_queue)
        report_queue(transfer_queue, "transfer");
}

void VKState::late_init(const Config &cfg, const std::string_view game_id, MemState &mem) {
    this->mem = &mem;

    // cleanup(true) stops the previous app's GPU wait thread and aborts the queue.
    // Allow the next app's context to use the persistent renderer queue again.
    request_queue.reset();

    const bool use_high_accuracy = cfg.current_config.high_accuracy;
    features.emulate_vita_precision = use_high_accuracy;
    // Recompute session features from device capabilities, not the previous game's choices.
    features.support_shader_interlock = supports_shader_interlock && use_high_accuracy;
    features.preserve_f16_nan_as_u16 = features.support_shader_interlock && physical_device_features.independentBlend;
    features.direct_fragcolor = !features.support_shader_interlock;
    features.use_texture_viewport = support_standard_layout && !use_high_accuracy;

    LOG_INFO("Vulkan rendering settings for {}: accuracy={}, shader interlock={}, texture viewport={}",
        game_id, use_high_accuracy ? "High" : "Standard", features.support_shader_interlock, features.use_texture_viewport);
    LOG_INFO("Vulkan RGBA4444 render surfaces: {}",
        features.support_shader_interlock ? "RGBA8 fallback (typed storage image required by shader interlock)"
                                          : (support_native_rgba4_surface ? "native" : "RGBA8 fallback (native surface usages unsupported)"));
    LOG_INFO("Vulkan raw F16 render surfaces: {}", features.preserve_f16_nan_as_u16);

    // shader interlock is more accurate but slower
    if (features.support_shader_interlock) {
        LOG_INFO("Using shader interlock for accurate framebuffer fetch emulation");
    }

    LOG_INFO("Vulkan RGBA4444 render surfaces: {}",
        features.support_shader_interlock ? "RGBA8 fallback (typed storage image required by shader interlock)"
                                          : (support_native_rgba4_surface ? "native" : "RGBA8 fallback (native surface usages unsupported)"));

    // texture viewport is faster but not entirely accurate
    if (features.use_texture_viewport) {
        LOG_INFO("The Vulkan renderer is using texture viewport for better performance");
    }

    // parse the mapping method
    auto &config_mapping = cfg.current_config.memory_mapping;
    MappingMethod request_mapping = MappingMethod::Disabled;
    if (config_mapping == "double-buffer")
        request_mapping = MappingMethod::DoubleBuffer;
    else if (config_mapping == "external-host")
        request_mapping = MappingMethod::ExernalHost;
    else if (config_mapping == "page-table")
        request_mapping = MappingMethod::PageTable;
#ifdef __ANDROID__
    else if (config_mapping == "native-buffer")
        request_mapping = MappingMethod::NativeBuffer;
#endif
    const std::string_view mapping_string[] = { "Disabled", "Double buffer", "External Host", "Page Table", "Native Buffer" };

    if ((1 << static_cast<int>(request_mapping)) & supported_mapping_methods_mask) {
        // we support the requested mapping method
        mapping_method = request_mapping;
    } else {
        mapping_method = (supported_mapping_methods_mask & (1 << static_cast<int>(MappingMethod::DoubleBuffer)))
            ? MappingMethod::DoubleBuffer
            : MappingMethod::Disabled;
        LOG_WARN("Memory mapping method '{}' is unsupported; using '{}'", config_mapping, mapping_string[static_cast<int>(mapping_method)]);
    }

    features.enable_memory_mapping = mapping_method != MappingMethod::Disabled;

#ifdef __ANDROID__
    if (mapping_method == MappingMethod::NativeBuffer) {
        // dynamically load the symbols
        void *libandroid = dlopen("libandroid.so", RTLD_LAZY);
        _AHardwareBuffer_getNativeHandle = reinterpret_cast<decltype(_AHardwareBuffer_getNativeHandle)>(dlsym(libandroid, "AHardwareBuffer_getNativeHandle"));
        _AHardwareBuffer_allocate = reinterpret_cast<decltype(_AHardwareBuffer_allocate)>(dlsym(libandroid, "AHardwareBuffer_allocate"));
        _AHardwareBuffer_lock = reinterpret_cast<decltype(_AHardwareBuffer_lock)>(dlsym(libandroid, "AHardwareBuffer_lock"));
        _AHardwareBuffer_unlock = reinterpret_cast<decltype(_AHardwareBuffer_unlock)>(dlsym(libandroid, "AHardwareBuffer_unlock"));
        _AHardwareBuffer_release = reinterpret_cast<decltype(_AHardwareBuffer_release)>(dlsym(libandroid, "AHardwareBuffer_release"));
    }
#endif

    LOG_INFO("Using the following memory mapping method: {}", mapping_string[static_cast<int>(mapping_method)]);

#if defined(__linux__) && !defined(__ANDROID__) // According to my tests (Macdu), mprotect on buffers (mapped with external memory host) only works with Nvidia drivers
    surface_cache.can_mprotect_mapped_memory = mapping_method == MappingMethod::DoubleBuffer
        || std::string_view(physical_device_properties.deviceName).contains("NVIDIA");
#endif

    pipeline_cache.init(support_rasterized_order_access);

    texture_cache.init(true, texture_folder(), game_id);

    // The gpu wait thread runs before any command, so a request queued without a context, like a
    // transfer's sync signal, and a finish both find it
    if (features.enable_memory_mapping && !gpu_request_wait_thread.joinable())
        gpu_request_wait_thread = std::thread(&VKState::wait_thread_function, this, std::cref(mem));
}

void VKState::cleanup(const bool preserve_frontend) {
    const auto release_descriptor_sets = [](FrameDescriptor &descriptor) {
        std::vector<vk::DescriptorSet>().swap(descriptor.sets);
        descriptor.descriptors_idx = 0;
    };

    device.waitIdle();

    request_queue.abort();
    if (gpu_request_wait_thread.joinable())
        gpu_request_wait_thread.join();

    // callbacks that were never run still own their std::function
    for (auto pending = request_queue.take_all(); !pending.empty(); pending.pop()) {
        if (auto *callback = std::get_if<CallbackRequest>(&pending.front()))
            delete callback->callback;
    }

    context = nullptr;

    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        frames[i].rendered_fences.clear();
        for (auto &descriptor : frames[i].vert_descriptors)
            release_descriptor_sets(descriptor);
        for (auto &descriptor : frames[i].frag_descriptors)
            release_descriptor_sets(descriptor);
        release_descriptor_sets(frames[i].color_descriptor);
    }

    pipeline_cache.cleanup();

    for (int i = 0; i < MAX_FRAMES_RENDERING; i++)
        frames[i].destroy_queue.destroy_objects();

    if (!preserve_frontend) {
        screen_renderer.cleanup();
        overlay_renderer.destroy();
    }

    surface_cache.cleanup();

    texture_cache.cleanup();

    const auto release_mappings = [&](auto &mappings) {
        for (auto &[addr, mapping] : mappings) {
            if (auto *ext = std::get_if<ExternalBuffer>(&mapping.buffer_impl)) {
                device.destroyBuffer(mapping.buffer);
                device.freeMemory(ext->memory);
#ifdef __ANDROID__
                if (mapping_method == MappingMethod::NativeBuffer && ext->extra) {
                    AHardwareBuffer *hardware_buffer = reinterpret_cast<AHardwareBuffer *>(ext->extra);
                    _AHardwareBuffer_unlock(hardware_buffer, nullptr);
                    if (support_android_buffer_import)
                        _AHardwareBuffer_release(hardware_buffer);
                }
#endif
            }
        }
        mappings.clear();
    };
    release_mappings(mapped_memories);
    for (auto &[_, mappings] : process_mapped_memories) {
        if (!mappings.empty())
            LOG_ERROR("Releasing {} process GPU mappings left during renderer cleanup", mappings.size());
        release_mappings(mappings);
    }
    process_mapped_memories.clear();
    buffer_trapping.trapped_buffers.clear();

    // These fallback resources belong to the persistent Vulkan device and are
    // reused by later app sessions when the frontend is preserved.
    if (!preserve_frontend) {
        default_image.destroy();
        default_mask.destroy();
        default_cube_image.destroy();
        default_raw_image.destroy();
        default_buffer.destroy();
    }

    for (auto &pool : frame_descriptor_pools)
        device.destroy(pool);
    frame_descriptor_pools.clear();

    if (!preserve_frontend) {
        for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
            device.destroy(frames[i].render_pool);
            frames[i].render_pool = nullptr;
            device.destroy(frames[i].prerender_pool);
            frames[i].prerender_pool = nullptr;
        }

        device.destroy(general_command_pool);
        general_command_pool = nullptr;
        device.destroy(transfer_command_pool);
        transfer_command_pool = nullptr;
        device.destroy(multithread_command_pool);
        multithread_command_pool = nullptr;

        allocator.destroy();

        vkutil::deinit();

        device.destroy();

        if (debug_messenger) {
            instance.destroyDebugUtilsMessengerEXT(debug_messenger);
            debug_messenger = nullptr;
        }
        if (debug_report) {
            instance.destroyDebugReportCallbackEXT(debug_report);
            debug_report = nullptr;
        }

        instance.destroy();
    }

    gxp_ptr_map.clear();
    shaders_cache_hashs.clear();
    if (!preserve_frontend)
        request_queue.reset();
    else
        request_queue.abort();
    if (!preserve_frontend) {
        frame_timestamp = 1;
        last_frame_waited = 0;
    }
    current_frame_idx = 1;
    last_scene_id = 0;
    shaders_count_compiled = 0;
    programs_count_pre_compiled = 0;
    should_display = false;
    render_abort = false;
    precompile_queue.clear();
    precompile_requested = false;
    precompile_complete.store(false, std::memory_order_relaxed);
    precompile_progress = 0;
    precompile_total = 0;
}

void VKState::render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) {
    // we are displaying this frame, wait for a new one
    should_display = false;

    DisplayFrameInfo frame;
    DisplayFrameInfo background;
    DisplayMergeConfig merge_config;
    SceUID active_display_pid;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = display.next_rendered_frame;
        background = display.background_frame;
        merge_config = display.merge_configs[0];
        active_display_pid = display.active_display_pid;
    }

    static std::set<std::pair<SceUID, uint64_t>> logged_display_frames;
    if (!frame.base) {
        logged_display_frames.clear();
    } else {
        const uint64_t frame_base = frame.base.address();
        if (logged_display_frames.emplace(frame.owner_pid, frame_base).second) {
            const uint64_t frame_bytes = uint64_t(frame.pitch) * frame.image_size.y * 4;
            LOG_DEBUG("Presentation framebuffer: owner PID {}, base {:#x}, pitch {}, size {}x{}, bytes {}",
                frame.owner_pid, frame_base, frame.pitch, frame.image_size.x, frame.image_size.y, frame_bytes);
        }
    }

    static bool has_logged_display_selection = false;
    static SceUID last_active_display_pid = -1;
    static SceUID last_foreground_pid = -1;
    static SceUID last_background_pid = -1;
    static int last_foreground_width = 0;
    static int last_foreground_height = 0;
    static int last_background_width = 0;
    static int last_background_height = 0;
    static bool last_foreground_software = false;
    static bool last_background_software = false;
    static SceUInt32 last_merge_alpha = 0;
    const int foreground_width = frame.image_size.x;
    const int foreground_height = frame.image_size.y;
    const int background_width = background.image_size.x;
    const int background_height = background.image_size.y;
    const bool foreground_software = static_cast<bool>(frame.software_pixels);
    const bool background_software = static_cast<bool>(background.software_pixels);
    if (!has_logged_display_selection || last_active_display_pid != active_display_pid
        || last_foreground_pid != frame.owner_pid || last_background_pid != background.owner_pid
        || last_foreground_width != foreground_width || last_foreground_height != foreground_height
        || last_background_width != background_width || last_background_height != background_height
        || last_foreground_software != foreground_software || last_background_software != background_software
        || last_merge_alpha != merge_config.alpha) {
        LOG_INFO("Display composition selection: active PID {}, foreground PID {} {}x{} software={}, "
                 "background PID {} {}x{} software={}, merge alpha={}/256",
            active_display_pid, frame.owner_pid, foreground_width, foreground_height, foreground_software,
            background.owner_pid, background_width, background_height, background_software, merge_config.alpha);
        has_logged_display_selection = true;
        last_active_display_pid = active_display_pid;
        last_foreground_pid = frame.owner_pid;
        last_background_pid = background.owner_pid;
        last_foreground_width = foreground_width;
        last_foreground_height = foreground_height;
        last_background_width = background_width;
        last_background_height = background_height;
        last_foreground_software = foreground_software;
        last_background_software = background_software;
        last_merge_alpha = merge_config.alpha;
    }

    const uint32_t max_image_size = physical_device.getProperties().limits.maxImageDimension2D;
    const auto valid_dimensions = [max_image_size](const DisplayFrameInfo &info) {
        return info.image_size.x > 0 && info.image_size.y > 0
            && info.image_size.x <= 1920 && info.image_size.y <= 1088
            && static_cast<uint32_t>(info.image_size.x) <= max_image_size
            && static_cast<uint32_t>(info.image_size.y) <= max_image_size;
    };
    const auto valid_software_frame = [&valid_dimensions](const DisplayFrameInfo &info) {
        if (!info.software_pixels || !valid_dimensions(info))
            return false;
        const uint64_t bytes = uint64_t(info.image_size.x) * uint64_t(info.image_size.y) * 4;
        return bytes <= info.software_pixels->size();
    };
    const bool has_background = valid_software_frame(background);
    if (background.software_pixels && !has_background)
        LOG_ERROR_ONCE("Ignoring invalid captured background framebuffer");
    const bool has_frame = frame.software_pixels ? valid_software_frame(frame)
                                                 : bool(frame.base) && valid_dimensions(frame) && frame.pitch >= static_cast<uint32_t>(frame.image_size.x)
            && frame.pitch - static_cast<uint32_t>(frame.image_size.x) < 512;
    if ((frame.software_pixels || frame.base) && !has_frame)
        LOG_ERROR_ONCE("Ignoring invalid captured foreground framebuffer");
    const bool display_off = display.power_display_off.load(std::memory_order_acquire);

    update_overlays();
    bool has_overlays = false;
    if (overlay_manager) {
        overlay_manager->lock_shared();
        has_overlays = overlay_manager->has_visible();
        overlay_manager->unlock_shared();
    }

    const bool invalid_frame = (frame.software_pixels || frame.base) && !has_frame;
    if (!display_off && !has_frame && !has_background && !has_overlays && !invalid_frame)
        return;

    if (!screen_renderer.acquire_swapchain_image())
        return;

    if (display_off) {
        screen_renderer.begin_default_render_pass();
        should_display = true;
        return;
    }

    // store viewport for touch
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        const SceIVector2 frame_size = has_frame ? frame.image_size : background.image_size;
        display.viewport_frame_size = frame_size;
        display.viewport_drawable_w = static_cast<int>(screen_renderer.extent.width);
        display.viewport_drawable_h = static_cast<int>(screen_renderer.extent.height);
        const DisplayRect rect = display_rect(display_aspect_ratio(frame_size.x, frame_size.y), screen_renderer.extent.width, screen_renderer.extent.height);
        display.viewport_x = rect.x;
        display.viewport_y = rect.y;
        display.viewport_w = rect.w;
        display.viewport_h = rect.h;
    }

    if (has_overlays && screen_renderer.current_cmd_buffer) {
        overlay_renderer.prepare(screen_renderer.current_cmd_buffer,
            *overlay_manager,
            display.viewport_w, display.viewport_h,
            screen_renderer.swapchain_image_idx);
    }

    vk::ImageView surface_handle;
    vk::ImageLayout layout = vk::ImageLayout::eGeneral;
    Viewport viewport{};
    if (has_frame) {
        // Check if the surface exists
        viewport.width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
        viewport.height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);

        if (!frame.software_pixels)
            surface_handle = surface_cache.sourcing_color_surface_for_presentation(mem, frame.base, frame.pitch, viewport);
    }

    const bool upload_foreground = has_frame && !surface_handle;
    const vk::DeviceSize background_size = has_background
        ? vk::DeviceSize(background.image_size.x) * background.image_size.y * 4
        : 0;
    const uint32_t upload_pitch = frame.software_pixels ? static_cast<uint32_t>(frame.image_size.x) : frame.pitch;
    const vk::DeviceSize foreground_size = upload_foreground ? vk::DeviceSize(upload_pitch) * frame.image_size.y * 4 : 0;
    if (has_frame)
        screen_renderer.frame_aspect = display_aspect_ratio(frame.image_size.x, frame.image_size.y);
    else if (has_background)
        screen_renderer.frame_aspect = display_aspect_ratio(background.image_size.x, background.image_size.y);
    if (background_size || foreground_size) {
        screen_renderer.ensure_surface_staging_capacity(background_size + foreground_size);
        auto &buffer = screen_renderer.vita_surface_staging[screen_renderer.swapchain_image_idx];
        auto *staging = static_cast<uint8_t *>(buffer.mapped_data);
        if (has_background)
            std::memcpy(staging, background.software_pixels->data(), static_cast<size_t>(background_size));
        if (upload_foreground) {
            const void *pixels = frame.software_pixels ? frame.software_pixels->data() : frame.base.get(mem);
            std::memcpy(staging + background_size, pixels, static_cast<size_t>(foreground_size));
        }
        allocator.flushAllocation(buffer.allocation, 0, background_size + foreground_size);
    }

    const auto upload = [&](const DisplayFrameInfo &info, vkutil::Image &image, uint32_t pitch, vk::DeviceSize offset) {
        if (!image.image || info.image_size.x != image.width || info.image_size.y != image.height) {
            image.destroy();
            image = vkutil::Image(info.image_size.x, info.image_size.y, vk::Format::eR8G8B8A8Unorm);
            image.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        }

        auto &cmd_buffer = screen_renderer.current_cmd_buffer;
        image.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
        vk::BufferImageCopy region{
            .bufferOffset = offset,
            .bufferRowLength = pitch,
            .bufferImageHeight = static_cast<uint32_t>(info.image_size.y),
            .imageSubresource = vkutil::color_subresource_layer,
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { static_cast<uint32_t>(info.image_size.x), static_cast<uint32_t>(info.image_size.y), 1 }
        };
        cmd_buffer.copyBufferToImage(screen_renderer.vita_surface_staging[screen_renderer.swapchain_image_idx].buffer,
            image.image, vk::ImageLayout::eTransferDstOptimal, region);
        image.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage);
        return Viewport{
            .offset_x = 0, .offset_y = 0, .width = static_cast<uint32_t>(info.image_size.x), .height = static_cast<uint32_t>(info.image_size.y), .texture_width = static_cast<uint32_t>(info.image_size.x), .texture_height = static_cast<uint32_t>(info.image_size.y)
        };
    };

    if (upload_foreground) {
        auto &image = screen_renderer.vita_surface[screen_renderer.swapchain_image_idx];
        viewport = upload(frame, image, upload_pitch, background_size);
        surface_handle = image.view;
        layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    if (has_background) {
        auto &image = screen_renderer.background_surface[screen_renderer.swapchain_image_idx];
        const Viewport background_viewport = upload(background, image, static_cast<uint32_t>(background.image_size.x), 0);
        screen_renderer.compose(image.view, background_viewport, surface_handle, layout, viewport,
            merge_config.alpha / 256.0f);
    } else if (has_frame) {
        screen_renderer.render(surface_handle, layout, viewport);
    } else {
        screen_renderer.begin_default_render_pass();
    }

    if (has_overlays && screen_renderer.current_cmd_buffer) {
        overlay_renderer.render(screen_renderer.current_cmd_buffer,
            screen_renderer.default_render_pass,
            screen_renderer.extent,
            display.viewport_x, display.viewport_y,
            display.viewport_w, display.viewport_h);
    }
}

void VKState::swap_window() {
    screen_renderer.swap_window();

    // look once a frame if we need to save the pipeline cache
    const auto time_s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (time_s >= pipeline_cache.next_pipeline_cache_save) {
        pipeline_cache.save_pipeline_cache();

        pipeline_cache.next_pipeline_cache_save = std::numeric_limits<uint64_t>::max();
    }
}

std::vector<uint32_t> VKState::dump_frame(DisplayState &display, uint32_t &width, uint32_t &height, bool include_background) {
    DisplayFrameInfo frame;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = include_background && display.background_frame.software_pixels ? display.background_frame : display.next_rendered_frame;
    }

    if (frame.software_pixels) {
        if (frame.image_size.x <= 0 || frame.image_size.y <= 0) {
            width = height = 0;
            return {};
        }
        const uint64_t count = uint64_t(frame.image_size.x) * uint64_t(frame.image_size.y);
        if (count > frame.software_pixels->size() / sizeof(uint32_t)) {
            width = height = 0;
            return {};
        }
        width = static_cast<uint32_t>(frame.image_size.x);
        height = static_cast<uint32_t>(frame.image_size.y);
        std::vector<uint32_t> pixels(static_cast<size_t>(count));
        std::memcpy(pixels.data(), frame.software_pixels->data(), pixels.size() * sizeof(uint32_t));
        return pixels;
    }
    width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
    height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);
    return surface_cache.dump_frame(*mem, frame.base, width, height, frame.pitch);
}

uint32_t VKState::get_features_mask() {
    union {
        struct {
            bool use_shader_interlock : 1;
            bool use_texture_viewport : 1;
            bool use_memory_mapping : 1;
            bool use_rgb_attributes : 1;
            bool use_scaled_attributes : 1;
            bool use_f16_conversion : 1;
            bool use_unclamped_depth : 1;
            bool f16_float_controls : 1;
            bool emulate_vita_precision : 1;
            bool preserve_f16_nan_as_u16 : 1;
        };
        uint32_t value;
    } features_mask;
    static_assert(sizeof(features_mask) == sizeof(uint32_t));

    features_mask.value = 0;
    features_mask.use_shader_interlock = features.support_shader_interlock;
    features_mask.use_texture_viewport = features.use_texture_viewport;
    features_mask.use_memory_mapping = features.enable_memory_mapping;
    features_mask.use_rgb_attributes = features.support_rgb_attributes;
    features_mask.use_scaled_attributes = pipeline_cache.support_scaled_vertex_attribute;
    features_mask.use_f16_conversion = features.use_f16_conversion;
    features_mask.use_unclamped_depth = support_unclamped_depth;
    features_mask.f16_float_controls = features.f16_float_controls;
    features_mask.emulate_vita_precision = features.emulate_vita_precision;
    features_mask.preserve_f16_nan_as_u16 = features.preserve_f16_nan_as_u16;

    return features_mask.value;
}

int VKState::get_supported_filters() {
    int filters = static_cast<int>(Filter::NEAREST) | static_cast<int>(Filter::BILINEAR) | static_cast<int>(Filter::BICUBIC) | static_cast<int>(Filter::FXAA) | static_cast<int>(Filter::SMAA);
    if (support_fsr)
        filters |= static_cast<int>(Filter::FSR);
    return filters;
}

void VKState::set_screen_filter(const std::string_view &filter) {
    if (filter == "FSR" && !support_fsr) {
        LOG_WARN("Trying to enable FSR but the GPU does not support it");
        renderer::send_single_command(*this, nullptr, renderer::CommandOpcode::SetScreenFilter, false, new std::string());
        return;
    }

    renderer::send_single_command(*this, nullptr, renderer::CommandOpcode::SetScreenFilter, false, new std::string(filter));
}

bool VKState::map_memory(MemState &mem, Ptr<void> address, uint32_t size) {
    assert(features.enable_memory_mapping);
    // the address should be 4K aligned
    assert((address.address() & 4095) == 0);
    auto &mappings = &mem == this->mem ? mapped_memories : process_mapped_memories[&mem];
    constexpr vk::BufferUsageFlags mapped_memory_flags = vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;

    auto find_mem_type_with_flag = [&](const vk::MemoryPropertyFlags flags, uint32_t hardware_types) {
        while (hardware_types != 0) {
            // try to find a cached memory type
            int mapped_memory_type = std::countr_zero(hardware_types);
            hardware_types -= (1 << mapped_memory_type);

            if ((physical_device_memory.memoryTypes[mapped_memory_type].propertyFlags & flags) == flags)
                return mapped_memory_type;
        }
        return -1;
    };

    auto find_suitable_mapped_type = [&](uint32_t hardware_types) {
        // first try to find a memory that is both coherent and cached
        int mapped_memory_type = find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached, hardware_types);
        if (mapped_memory_type == -1)
            // then only coherent (lower performance)
            mapped_memory_type = find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent, hardware_types);

        if (mapped_memory_type == -1) {
            static bool has_happened = false;
            LOG_CRITICAL_IF(!has_happened, "No coherent memory available for memory mapping!");
            has_happened = true;
            mapped_memory_type = std::countr_zero(hardware_types);
        }

        return static_cast<uint32_t>(mapped_memory_type);
    };

    switch (mapping_method) {
    case MappingMethod::NativeBuffer: {
#ifdef __ANDROID__
        // if we get there, this means we support the hardware buffer extension
        AHardwareBuffer_Desc buffer_desc{
            .width = static_cast<uint32_t>(size + KiB(4)),
            .height = 1,
            .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_BLOB,
            .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_MASK | AHARDWAREBUFFER_USAGE_CPU_WRITE_MASK,
        };
        AHardwareBuffer *buffer;
        int err = _AHardwareBuffer_allocate(&buffer_desc, &buffer);
        if (err != 0) {
            LOG_ERROR("Failed to allocate Android hardware buffer, error {}", err);
            return false;
        }
        void *mapped_location;
        err = _AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_MASK | AHARDWAREBUFFER_USAGE_CPU_WRITE_MASK, -1, nullptr, &mapped_location);
        if (err != 0) {
            LOG_ERROR("Failed to lock Android hardware buffer, error {}", err);
            return false;
        }

        vk::DeviceMemory device_memory;
        // prefer this extension
        if (support_android_buffer_import) {
            const vk::AndroidHardwareBufferPropertiesANDROID hardware_props = device.getAndroidHardwareBufferPropertiesANDROID(*buffer);

            uint32_t mapped_memory_type = find_suitable_mapped_type(hardware_props.memoryTypeBits);
            vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportAndroidHardwareBufferInfoANDROID, vk::MemoryAllocateFlagsInfo> alloc_info{
                vk::MemoryAllocateInfo{
                    .allocationSize = size + KiB(4),
                    .memoryTypeIndex = mapped_memory_type },
                vk::ImportAndroidHardwareBufferInfoANDROID{
                    .buffer = buffer },
                vk::MemoryAllocateFlagsInfo{
                    .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
            };
            device_memory = device.allocateMemory(alloc_info.get());
        } else {
            const native_handle_t *handle = _AHardwareBuffer_getNativeHandle(buffer);
            if (handle == nullptr || handle->numFds == 0 || handle->data[0] == -1) {
                LOG_ERROR("Failed to get native handle");
                return false;
            }

            int fd = handle->data[0];
            const vk::MemoryFdPropertiesKHR fd_props = device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd, fd);
            uint32_t mapped_memory_type = find_suitable_mapped_type(fd_props.memoryTypeBits);
            vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryFdInfoKHR, vk::MemoryAllocateFlagsInfo> alloc_info{
                vk::MemoryAllocateInfo{
                    .allocationSize = size + KiB(4),
                    .memoryTypeIndex = mapped_memory_type },
                vk::ImportMemoryFdInfoKHR{
                    .handleType = vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd,
                    .fd = fd },
                vk::MemoryAllocateFlagsInfo{
                    .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
            };
            device_memory = device.allocateMemory(alloc_info.get());
        }

        vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfoKHR> buffer_info{
            vk::BufferCreateInfo{
                .size = size + KiB(4),
                .usage = mapped_memory_flags,
                .sharingMode = vk::SharingMode::eExclusive },
            vk::ExternalMemoryBufferCreateInfoKHR{
                .handleTypes = support_android_buffer_import ? vk::ExternalMemoryHandleTypeFlagBits::eAndroidHardwareBufferANDROID : vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd }
        };
        const vk::Buffer mapped_buffer = device.createBuffer(buffer_info.get());
        device.bindBufferMemory(mapped_buffer, device_memory, 0);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = mapped_buffer
        };
        const uintptr_t buffer_address = device.getBufferAddress(address_info);

        if (!add_external_mapping(mem, address.address(), size, reinterpret_cast<uint8_t *>(mapped_location))) {
            device.destroyBuffer(mapped_buffer);
            device.freeMemory(device_memory);
            _AHardwareBuffer_unlock(buffer, nullptr);
            if (support_android_buffer_import)
                _AHardwareBuffer_release(buffer);
            return false;
        }
        mappings[address.address()] = { address.address(), ExternalBuffer{ device_memory, buffer }, mapped_buffer, size, buffer_address };
#else
        LOG_CRITICAL("Native buffer is only supported on Android!\n");
        return false;
#endif
        break;
    }
    case MappingMethod::PageTable: {
        // add 4 KiB because we can as an easy way to prevent crashes due to memory accesses right after the memory boundary
        // also make sure later the mapped address is 4K aligned
        vkutil::Buffer buffer(size + KiB(4));
        constexpr vma::AllocationCreateInfo memory_mapped_alloc = {
            .flags = vma::AllocationCreateFlagBits::eMapped | vma::AllocationCreateFlagBits::eHostAccessSequentialWrite,
            .usage = vma::MemoryUsage::eAutoPreferHost,
            .requiredFlags = vk::MemoryPropertyFlagBits::eHostCoherent,
            .preferredFlags = vk::MemoryPropertyFlagBits::eHostCached,
        };
        // ask for a 4 KiB aligned buffer so the host memory already is, the offset below is then 0 and
        // the buffer offsets (surface copies for example) keep the alignment of the guest address
        buffer.init_buffer(mapped_memory_flags, memory_mapped_alloc, KiB(4));
        const uintptr_t buffer_ptr_val = std::bit_cast<uintptr_t>(buffer.mapped_data);
        const uintptr_t buffer_offset = align(buffer_ptr_val, KiB(4)) - buffer_ptr_val;
        buffer.mapped_data = std::bit_cast<void *>(buffer_ptr_val + buffer_offset);
        LOG_DEBUG_IF(buffer_offset != 0, "The page table buffer for 0x{:X} starts {} bytes before the 4 KiB boundary", address.address(), buffer_offset);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = buffer.buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info) + buffer_offset;
        const vk::Buffer mapped_buffer = buffer.buffer;

        if (!add_external_mapping(mem, address.address(), size, static_cast<uint8_t *>(buffer.mapped_data)))
            return false;
        mappings[address.address()] = { address.address(), std::move(buffer), mapped_buffer, size, buffer_address, static_cast<uint32_t>(buffer_offset) };
        break;
    }

    case MappingMethod::ExernalHost: {
        void *host_address = address.get(mem);
        auto host_mem_props = device.getMemoryHostPointerPropertiesEXT(vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, host_address);
        assert(host_mem_props.memoryTypeBits != 0);

        int mapped_memory_type = -1;
        auto find_mem_type_with_flag = [&](const vk::MemoryPropertyFlags flags) {
            uint32_t host_mem_types = host_mem_props.memoryTypeBits;
            while (host_mem_types != 0) {
                // try to find a cached memory type
                mapped_memory_type = std::countr_zero(host_mem_types);
                host_mem_types -= (1 << mapped_memory_type);

                if ((physical_device_memory.memoryTypes[mapped_memory_type].propertyFlags & flags) == flags)
                    return;
            }

            mapped_memory_type = -1;
        };

        // first try to find a memory that is both coherent and cached
        find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached);
        if (mapped_memory_type == -1)
            // then only coherent (lower performance)
            find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent);

        if (mapped_memory_type == -1) {
            LOG_CRITICAL_ONCE("No coherent memory available for memory mapping, this may be caused by an old driver!");
            mapped_memory_type = std::countr_zero(host_mem_props.memoryTypeBits);
        }

        vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryHostPointerInfoEXT, vk::MemoryAllocateFlagsInfo> alloc_info{
            vk::MemoryAllocateInfo{
                .allocationSize = size,
                .memoryTypeIndex = static_cast<uint32_t>(mapped_memory_type) },
            vk::ImportMemoryHostPointerInfoEXT{
                .handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
                .pHostPointer = host_address },
            vk::MemoryAllocateFlagsInfo{
                .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
        };
        const vk::DeviceMemory device_memory = device.allocateMemory(alloc_info.get());

        vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfoKHR> buffer_info{
            vk::BufferCreateInfo{
                .size = size,
                .usage = mapped_memory_flags,
                .sharingMode = vk::SharingMode::eExclusive },
            vk::ExternalMemoryBufferCreateInfoKHR{
                .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT }
        };
        const vk::Buffer mapped_buffer = device.createBuffer(buffer_info.get());
        device.bindBufferMemory(mapped_buffer, device_memory, 0);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = mapped_buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info);

        mappings[address.address()] = { address.address(), ExternalBuffer{ device_memory, nullptr }, mapped_buffer, size, buffer_address };
        break;
    }

    case MappingMethod::DoubleBuffer: {
        vkutil::Buffer buffer(size + KiB(4));
        constexpr vma::AllocationCreateInfo double_buffer_alloc{
            .flags = vma::AllocationCreateFlagBits::eHostAccessRandom | vma::AllocationCreateFlagBits::eMapped,
            .usage = vma::MemoryUsage::eAutoPreferHost,
            .requiredFlags = vk::MemoryPropertyFlagBits::eHostCoherent,
            .preferredFlags = vk::MemoryPropertyFlagBits::eHostCached
        };
        buffer.init_buffer(mapped_memory_flags, double_buffer_alloc);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = buffer.buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info);
        const vk::Buffer mapped_buffer = buffer.buffer;
        mappings[address.address()] = { address.address(), std::move(buffer), mapped_buffer, size, buffer_address };
        break;
    }

    default:
        LOG_CRITICAL("Mapping method not handled, report it to the devs!");
        return false;
    }

    return true;
}

bool VKState::unmap_memory(MemState &mem, Ptr<void> address) {
    assert(features.enable_memory_mapping);

    const bool primary = &mem == this->mem;
    auto process_it = process_mapped_memories.find(&mem);
    if (!primary && process_it == process_mapped_memories.end()) {
        LOG_CRITICAL("Could not find mapped memory for process");
        return false;
    }
    auto &mappings = primary ? mapped_memories : process_it->second;
    auto ite = mappings.find(address.address());
    if (ite == mappings.end()) {
        LOG_CRITICAL("Could not find mapped memory to erase");
        return false;
    }

    // we need to wait in case the buffer is being used
    device.waitIdle();

    switch (mapping_method) {
    case MappingMethod::ExernalHost:
        device.destroyBuffer(ite->second.buffer);
        device.freeMemory(std::get<ExternalBuffer>(ite->second.buffer_impl).memory);
        break;

    case MappingMethod::DoubleBuffer:
        if (primary) {
            remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size);
            // remove all the trapping related to these locations
            buffer_trapping.remove_range(address.address(), address.address() + ite->second.size);
        }
        break;

#ifdef __ANDROID__
    case MappingMethod::NativeBuffer: {
        if (!remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size))
            return false;
        device.destroyBuffer(ite->second.buffer);
        ExternalBuffer &buffer = std::get<ExternalBuffer>(ite->second.buffer_impl);
        device.freeMemory(buffer.memory);

        AHardwareBuffer *hardware_buffer = reinterpret_cast<AHardwareBuffer *>(buffer.extra);
        _AHardwareBuffer_unlock(hardware_buffer, nullptr);
        // When using external fd, it takes ownership of the handle, so don't release it in this case
        if (support_android_buffer_import)
            _AHardwareBuffer_release(hardware_buffer);
        break;
    }
#endif

    case MappingMethod::PageTable:
        if (!remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size))
            return false;
        break;

    default:
        LOG_CRITICAL("Mapping method not handled, report it to the devs!");
        return false;
    }
    mappings.erase(ite);
    if (!primary && mappings.empty())
        process_mapped_memories.erase(process_it);
    return true;
}

std::tuple<vk::Buffer, uint32_t> VKState::get_matching_mapping(MemState &mem, const Ptr<void> address) {
    const auto process = process_mapped_memories.find(&mem);
    if (&mem != this->mem && process == process_mapped_memories.end()) {
        LOG_ERROR("No Vulkan memory mappings for the calling process");
        return { nullptr, 0 };
    }
    const auto &mappings = &mem == this->mem ? mapped_memories : process->second;
    auto mapped_memory = mappings.lower_bound(address.address());
    if (mapped_memory == mappings.end()
        || uint64_t(mapped_memory->first) + mapped_memory->second.size <= address.address()) {
        LOG_ERROR("Could not find matching mapped buffer for vertex stream");
        return { nullptr, 0 };
    }

    // the mapped guest memory may start after the beginning of the buffer (page table method)
    return std::make_tuple(mapped_memory->second.buffer, mapped_memory->second.buffer_offset + address.address() - mapped_memory->first);
}

uint64_t VKState::get_matching_device_address(MemState &mem, const Address address) {
    const auto process = process_mapped_memories.find(&mem);
    if (&mem != this->mem && process == process_mapped_memories.end()) {
        LOG_ERROR("No Vulkan memory mappings for the calling process");
        return 0;
    }
    const auto &mappings = &mem == this->mem ? mapped_memories : process->second;
    auto mapped_memory = mappings.lower_bound(address);
    if (mapped_memory == mappings.end()
        || uint64_t(mapped_memory->first) + mapped_memory->second.size <= address) {
        LOG_ERROR("Could not find matching mapped buffer for vertex stream");
        return 0;
    }

    return mapped_memory->second.buffer_address + address - mapped_memory->first;
}

int VKState::get_max_anisotropic_filtering() {
    return static_cast<int>(physical_device_properties.limits.maxSamplerAnisotropy);
}

void VKState::set_anisotropic_filtering(int anisotropic_filtering) {
    texture_cache.anisotropic_filtering = anisotropic_filtering;
}

int VKState::get_max_2d_texture_width() {
    return static_cast<int>(physical_device_properties.limits.maxImageDimension2D);
}

void VKState::set_async_compilation(bool enable) {
    pipeline_cache.set_async_compilation(enable);
}

uint32_t VKState::get_gpu_version() {
    return physical_device_properties.driverVersion;
}

std::string_view VKState::get_gpu_name() {
    return physical_device_properties.deviceName.data();
}

} // namespace renderer::vulkan

static int get_supported_mapping_methods_mask(const vk::PhysicalDevice &gpu, const bool has_properties2, const vk::detail::DispatchLoaderDynamic &dispatch) {
    int mask = (1 << static_cast<int>(MappingMethod::Disabled));

#ifndef __APPLE__
    if (has_properties2) {
        bool support_buffer_device_address = false;
        bool support_standard_layout = false;
        bool support_external_memory = false;
#ifdef __ANDROID__
        bool support_android_buffer_import = false;
        bool support_unix_fd_import = false;
#endif
        for (const vk::ExtensionProperties &ext : gpu.enumerateDeviceExtensionProperties(nullptr, dispatch)) {
            const std::string_view name(ext.extensionName.data());
            if (name == vk::KHRBufferDeviceAddressExtensionName)
                support_buffer_device_address = true;
            else if (name == vk::KHRUniformBufferStandardLayoutExtensionName)
                support_standard_layout = true;
            else if (name == vk::EXTExternalMemoryHostExtensionName)
                support_external_memory = true;
#ifdef __ANDROID__
            else if (name == VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)
                support_android_buffer_import = true;
            else if (name == VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)
                support_unix_fd_import = true;
#endif
        }

        bool support_memory_mapping = true;
        if (support_buffer_device_address) {
            auto features = gpu.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceBufferDeviceAddressFeatures>(dispatch);
            support_buffer_device_address = static_cast<bool>(features.get<vk::PhysicalDeviceBufferDeviceAddressFeatures>().bufferDeviceAddress);
        }
        support_memory_mapping &= support_buffer_device_address;

        if (support_standard_layout) {
            auto features = gpu.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>(dispatch);
            support_standard_layout = static_cast<bool>(features.get<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>().uniformBufferStandardLayout);
        }
        support_memory_mapping &= support_standard_layout;

#ifdef __ANDROID__
        support_android_buffer_import &= SDL_GetAndroidSDKVersion() >= 26;
        support_unix_fd_import &= SDL_GetAndroidSDKVersion() >= 26;
#endif

        if (support_memory_mapping) {
            mask |= (1 << static_cast<int>(MappingMethod::DoubleBuffer));
            mask |= (1 << static_cast<int>(MappingMethod::PageTable));

            if (support_external_memory) {
                auto props = gpu.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>(dispatch);
                support_external_memory = (props.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>().minImportedHostPointerAlignment <= 4096);
            }

            if (support_external_memory)
                mask |= (1 << static_cast<int>(MappingMethod::ExernalHost));

#ifdef __ANDROID__
            if (support_android_buffer_import || support_unix_fd_import)
                mask |= (1 << static_cast<int>(MappingMethod::NativeBuffer));
#endif
        }
    }
#endif // !__APPLE__

    return mask;
}

renderer::VulkanDeviceInfo renderer::enumerate_vulkan_devices(const std::string &custom_driver_name) {
    VulkanDeviceInfo info;
    info.gpu_names.emplace_back("Automatic");
    info.custom_driver_requested = !custom_driver_name.empty();

    try {
        vk::detail::DispatchLoaderDynamic dispatch;
#ifdef __ANDROID__
        PFN_vkGetInstanceProcAddr vk_get_instance_proc_addr = android_driver::resolve_vk_get_instance_proc_addr(custom_driver_name);
        if (!vk_get_instance_proc_addr)
            return info;

        dispatch.init(vk_get_instance_proc_addr);
#else
        dispatch.init();
#endif

        vk::ApplicationInfo app_info{
            .apiVersion = VK_API_VERSION_1_0
        };

        std::vector<const char *> instance_extensions;
        bool has_properties2 = false;
#ifdef __APPLE__
        bool has_portability_extension = false;
#endif
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties(nullptr, dispatch)) {
            const std::string_view name(prop.extensionName.data());
            if (name == vk::KHRGetPhysicalDeviceProperties2ExtensionName) {
                instance_extensions.push_back(vk::KHRGetPhysicalDeviceProperties2ExtensionName);
                has_properties2 = true;
            }
#ifdef __APPLE__
            else if (name == vk::KHRPortabilityEnumerationExtensionName) {
                has_portability_extension = true;
            }
#endif
        }

#ifdef __APPLE__
        const auto portability_flags = configure_portability_enumeration(instance_extensions, has_portability_extension);
#endif
        vk::InstanceCreateInfo instance_info{
#ifdef __APPLE__
            .flags = portability_flags,
#endif
            .pApplicationInfo = &app_info,
        };
        instance_info.setPEnabledExtensionNames(instance_extensions);

        vk::UniqueInstance instance = vk::createInstanceUnique(instance_info, nullptr, dispatch);
        dispatch.init(instance.get(), dispatch.vkGetInstanceProcAddr);
        std::vector<vk::PhysicalDevice> physical_devices = instance->enumeratePhysicalDevices(dispatch);

        for (const vk::PhysicalDevice &gpu : physical_devices) {
            const vk::PhysicalDeviceProperties properties = gpu.getProperties(dispatch);
            info.gpu_names.emplace_back(properties.deviceName.data());
            info.mapping_method_masks.push_back(get_supported_mapping_methods_mask(gpu, has_properties2, dispatch));
        }

#ifdef __ANDROID__
        if (info.custom_driver_requested && !physical_devices.empty())
            info.custom_driver_loaded = android_driver::is_custom_driver_loaded(
                custom_driver_name,
                physical_devices.front().getProperties(dispatch).vendorID,
                physical_devices.front().getProperties(dispatch).driverVersion,
                physical_devices.front().getProperties(dispatch).deviceName.data());
#endif
    } catch (const std::exception &e) {
        LOG_WARN("Vulkan device enumeration failed: {}", e.what());
    }

    return info;
}

namespace renderer::vulkan {

void VKState::precompile_shader(const ShadersHash &hash, const Config &) {
    Sha256Hash empty_hash{};
    if (hash.vert != empty_hash) {
        pipeline_cache.precompile_shader(hash.vert);
    }
    if (hash.frag != empty_hash) {
        pipeline_cache.precompile_shader(hash.frag);
    }

    programs_count_pre_compiled++;
    LOG_TRACE("Program Compiled {}/{}", programs_count_pre_compiled, shaders_cache_hashs.size());
}

void VKState::precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &, const PrecompileProgress &on_progress) {
    const auto report = [&](PrecompileStage stage, int done, int total) {
        if (on_progress)
            on_progress(stage, done, total);
    };

    // the shaders of these programs, each one once
    std::vector<Sha256Hash> to_load;
    {
        const Sha256Hash empty_hash{};
        std::set<Sha256Hash> listed;
        for (const ShadersHash &hash : hashes) {
            for (const Sha256Hash &shader : { hash.vert, hash.frag }) {
                if (shader != empty_hash && !pipeline_cache.has_shader(shader) && listed.insert(shader).second)
                    to_load.push_back(shader);
            }
        }
    }

    // Loading: read the shaders, or translate them again
    const int total = static_cast<int>(to_load.size());
    std::vector<std::vector<uint32_t>> sources(to_load.size());
    report(PrecompileStage::Loading, 0, total);
    for (int i = 0; i < total; i++) {
        if (render_abort.load(std::memory_order_relaxed))
            return;
        sources[i] = pipeline_cache.load_precompiled_source(to_load[i], true);
        report(PrecompileStage::Loading, i + 1, total);
    }

    // Compiling: make the shader modules, the pipelines come from the pipeline cache once used
    report(PrecompileStage::Compiling, 0, total);
    for (int i = 0; i < total; i++) {
        if (render_abort.load(std::memory_order_relaxed))
            return;
        pipeline_cache.create_precompiled_module(to_load[i], sources[i]);
        sources[i] = {};
        report(PrecompileStage::Compiling, i + 1, total);
    }

    programs_count_pre_compiled += static_cast<uint32_t>(hashes.size());
    LOG_INFO("Programs compiled: {}/{}", programs_count_pre_compiled, shaders_cache_hashs.size());
}

void VKState::preclose_action() {
    // Stop the GPU request wait thread before destruction begins.
    request_queue.abort();

    // make sure we are in a game
    if (shaders_path.empty())
        return;

    pipeline_cache.save_pipeline_cache();
}

#ifdef __ANDROID__
bool VKState::support_custom_drivers() {
    // vendor ID 0x5143 is Qualcomm, being stock or turnip
    return physical_device_properties.vendorID == 0x5143;
}

void VKState::set_turbo_mode(bool set) {
#ifdef USE_ADRENO_TOOLS
    if (!support_custom_drivers())
        return;

    adrenotools_set_turbo(set);
#endif
}
#endif

BufferTrapping::BufferTrapping(VKState &state)
    : state(state) {}

TrappedBuffer *BufferTrapping::access_buffer(Address addr, uint32_t size, MemState &mem, bool always_trap, bool cover_everything) {
    if (&mem != state.mem) {
        temp_buffer.size = 0;
        temp_buffer.extra = ~0;
        const auto process = state.process_mapped_memories.find(&mem);
        if (process == state.process_mapped_memories.end()) {
            LOG_ERROR("No Vulkan buffer mappings for secondary process");
            return &temp_buffer;
        }
        const auto mapping = process->second.lower_bound(addr);
        if (mapping == process->second.end() || uint64_t(mapping->first) + mapping->second.size <= addr) {
            LOG_ERROR("Secondary Vulkan buffer at {} is not mapped", log_hex(addr));
            return &temp_buffer;
        }
        const uint64_t available = uint64_t(mapping->first) + mapping->second.size - addr;
        if (size > available) {
            LOG_ERROR("Secondary Vulkan buffer at {} needs {} bytes, only {} are mapped", log_hex(addr), size, available);
            return &temp_buffer;
        }
        auto *buffer = std::get_if<vkutil::Buffer>(&mapping->second.buffer_impl);
        if (!buffer || !buffer->mapped_data || !size) {
            LOG_ERROR("Secondary Vulkan buffer at {} cannot be uploaded", log_hex(addr));
            return &temp_buffer;
        }
        const GuestMemoryRange range{ addr, size };
        const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
        if (!pin) {
            LOG_ERROR("Secondary Vulkan buffer at {} is no longer allocated", log_hex(addr));
            return &temp_buffer;
        }
        temp_buffer.mapped_location = static_cast<uint8_t *>(buffer->mapped_data) + addr - mapping->first;
        bool readable = true;
        {
            const std::lock_guard lock(mem.protect_mutex);
            const uint64_t end = uint64_t(addr) + size;
            for (const auto &[start, segment] : mem.protect_tree) {
                if ((segment.perm == MemPerm::None || segment.perm == MemPerm::WriteOnly) && uint64_t(start) < end && uint64_t(start) + segment.size > addr)
                    readable = false;
            }
            if (readable) {
                for (uint32_t offset = 0; offset < size;) {
                    const Address current = addr + offset;
                    const uint32_t chunk = std::min<uint32_t>(size - offset, KiB(4) - current % KiB(4));
                    memcpy(temp_buffer.mapped_location + offset, Ptr<const uint8_t>(current).get(mem), chunk);
                    offset += chunk;
                }
            }
        }
        unpin_guest_memory(mem, pin);
        if (!readable) {
            LOG_ERROR("Secondary Vulkan buffer at {} is not readable", log_hex(addr));
            return &temp_buffer;
        }
        temp_buffer.size = size;
        return &temp_buffer;
    }
    // The declared size is an upper bound, not what the game allocated: copy the part that is
    // mapped rather than refusing the whole buffer
    {
        auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || mem_it->first + mem_it->second.size <= addr) {
            LOG_ERROR("Buffer at address {} is not mapped", log_hex(addr));
            temp_buffer.size = 0;
            temp_buffer.extra = ~0;
            return &temp_buffer;
        }
        const uint32_t available = mem_it->first + mem_it->second.size - addr;
        if (size > available) {
            LOG_WARN_ONCE("Buffer at address {} ({} bytes) runs past its mapped block, copying the {} bytes that are mapped", log_hex(addr), size, available);
            size = available;
        }
    }

    const bool is_buffer_small = (size < 3 * KiB(4));

    if (is_buffer_small && always_trap) {
        // overwise we may end up with trapping nothing
        cover_everything = true;
    } else if (is_buffer_small) {
        // not big enough to apply buffer trapping
        auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || mem_it->first + mem_it->second.size < addr + size) {
            LOG_ERROR("Buffer at address {} is not completely mapped", log_hex(addr));
            return &temp_buffer;
        }

        temp_buffer.size = size;
        temp_buffer.mapped_location = reinterpret_cast<uint8_t *>(std::get<vkutil::Buffer>(mem_it->second.buffer_impl).mapped_data);
        temp_buffer.mapped_location += addr - mem_it->first;
        temp_buffer.extra = ~0;

        memcpy(temp_buffer.mapped_location, Ptr<void>(addr).get(mem), size);
        return &temp_buffer;
    }

    auto it = trapped_buffers.find(addr);
    bool is_new = false;
    if (it != trapped_buffers.end()) {
        // must check if everything match
        TrappedBuffer &buffer = it->second;
        if (!buffer.dirty && buffer.size >= size)
            // nothing to change
            return &it->second;
    } else {
        it = trapped_buffers.emplace(std::piecewise_construct, std::forward_as_tuple(addr), std::forward_as_tuple()).first;
        is_new = true;
    }

    {
        // remove the following overlapping dirty buffers
        auto next_it = it;
        next_it++;
        while (next_it != trapped_buffers.end() && next_it->first < addr + size) {
            if (next_it->second.dirty)
                next_it = trapped_buffers.erase(next_it);
            else
                next_it++;
        }
    }
    it->second.size = size;
    it->second.dirty = false;
    it->second.extra = ~0;

    if (is_new) {
        // we must find the matching mapped buffer
        auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || mem_it->first + mem_it->second.size < addr + size) {
            LOG_ERROR("Buffer at address {} is not completely mapped", log_hex(addr));
            return &it->second;
        }

        it->second.mapped_location = reinterpret_cast<uint8_t *>(std::get<vkutil::Buffer>(mem_it->second.buffer_impl).mapped_data);
        it->second.mapped_location += addr - mem_it->first;
    }

    Address aligned_addr;
    uint32_t aligned_size;
    if (cover_everything) {
        aligned_addr = align_down(addr, KiB(4));
        aligned_size = align(addr + size, KiB(4)) - aligned_addr;
    } else {
        aligned_addr = align(addr, KiB(4));
        aligned_size = align_down(addr + size - aligned_addr, KiB(4));
    }
    add_protect(mem, aligned_addr, aligned_size, MemPerm::ReadOnly, [it](Address addr, bool write) {
        it->second.dirty = true;
        return true;
    });

    // copy back the data as it was non-existent or dirty
    memcpy(it->second.mapped_location, Ptr<void>(addr).get(mem), size);

    return &it->second;
}

void BufferTrapping::remove_range(Address start, Address end) {
    auto it = trapped_buffers.lower_bound(start);
    while (it != trapped_buffers.end() && it->first < end)
        it = trapped_buffers.erase(it);
}

} // namespace renderer::vulkan

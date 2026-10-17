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

#include "private.h"

#include <app/functions.h>
#include <audio/state.h>
#include <bgm_player/functions.h>
#include <config/functions.h>
#include <config/settings.h>
#include <config/state.h>
#include <dialog/state.h>
#include <display/state.h>
#include <gui-imgui/functions.h>
#include <gui-imgui/state.h>
#include <host/dialog/filesystem.h>
#include <io/functions.h>
#include <io/state.h>
#include <io/vfs.h>
#include <kernel/state.h>
#include <np/common.h>
#include <packages/sfo.h>
#include <regmgr/functions.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/texture_cache.h>
#include <vfs/mounts.h>
#include <vita_shell/functions.h>

#include <emuenv/state.h>

#include <cctype>
#include <fstream>
#include <random>
#include <string>
#include <util/fs.h>
#include <util/log.h>
#include <util/net_utils.h>
#ifdef __ANDROID__
#include <util/android_driver.h>
#endif

#include <SDL3/SDL_video.h>
#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#include <SDL3/SDL_camera.h>
#include <algorithm>
#include <array>
#include <camera/state.h>
#include <imgui_internal.h>
#include <pugixml.hpp>
#include <string_view>
#include <util/vector_utils.h>
#include <vector>

#undef ERROR

namespace gui {

#ifdef __ANDROID__
namespace {

JNIEnv *get_emulator_activity(jobject &activity, jclass &activity_class) {
    auto *env = reinterpret_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
    if (!env) {
        LOG_ERROR("JNI environment is unavailable for ImGui custom driver settings");
        return nullptr;
    }

    activity = reinterpret_cast<jobject>(SDL_GetAndroidActivity());
    if (!activity) {
        LOG_ERROR("Android activity is unavailable for ImGui custom driver settings");
        return nullptr;
    }

    activity_class = env->GetObjectClass(activity);
    if (!activity_class) {
        LOG_ERROR("Failed to resolve Android activity class for ImGui custom driver settings");
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        env->DeleteLocalRef(activity);
        activity = nullptr;
        return nullptr;
    }

    return env;
}

void release_emulator_activity(JNIEnv *env, jobject activity, jclass activity_class) {
    if (env->ExceptionCheck()) {
        LOG_ERROR("Android custom driver operation failed");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (activity_class)
        env->DeleteLocalRef(activity_class);
    if (activity)
        env->DeleteLocalRef(activity);
}

std::vector<std::string> get_custom_drivers() {
    std::vector<std::string> drivers;
    jobject activity = nullptr;
    jclass activity_class = nullptr;
    JNIEnv *env = get_emulator_activity(activity, activity_class);
    if (!env)
        return drivers;

    const jmethodID method = env->GetMethodID(activity_class, "getCustomDriversForGui", "()[Ljava/lang/String;");
    if (method) {
        auto *names = reinterpret_cast<jobjectArray>(env->CallObjectMethod(activity, method));
        if (names && !env->ExceptionCheck()) {
            const jsize count = env->GetArrayLength(names);
            drivers.reserve(static_cast<size_t>(count));
            for (jsize index = 0; index < count; ++index) {
                auto *name = reinterpret_cast<jstring>(env->GetObjectArrayElement(names, index));
                if (!name)
                    continue;
                const char *value = env->GetStringUTFChars(name, nullptr);
                if (value) {
                    drivers.emplace_back(value);
                    env->ReleaseStringUTFChars(name, value);
                }
                env->DeleteLocalRef(name);
                if (env->ExceptionCheck())
                    break;
            }
        }
        if (names)
            env->DeleteLocalRef(names);
    }
    release_emulator_activity(env, activity, activity_class);
    return drivers;
}

void add_custom_driver() {
    fs::path archive_path;
    const auto result = host::dialog::filesystem::open_file(archive_path, { { "Custom driver archive", { "zip" } } });
    if (result != host::dialog::filesystem::Result::SUCCESS) {
        if (result == host::dialog::filesystem::Result::ERROR)
            LOG_ERROR("Failed to select custom driver archive: {}", host::dialog::filesystem::get_error());
        return;
    }

    jobject activity = nullptr;
    jclass activity_class = nullptr;
    JNIEnv *env = get_emulator_activity(activity, activity_class);
    if (!env)
        return;

    const jmethodID method = env->GetMethodID(activity_class, "installCustomDriverForGui", "(Ljava/lang/String;)Ljava/lang/String;");
    if (method) {
        const std::string archive_path_utf8 = fs_utils::path_to_utf8(archive_path);
        jstring path = env->NewStringUTF(archive_path_utf8.c_str());
        if (path) {
            auto *installed_name = reinterpret_cast<jstring>(env->CallObjectMethod(activity, method, path));
            if (installed_name && !env->ExceptionCheck()) {
                const char *name = env->GetStringUTFChars(installed_name, nullptr);
                if (name && *name)
                    LOG_INFO("Successfully installed custom driver {}", name);
                else if (name)
                    LOG_ERROR("Failed to install custom driver from {}", archive_path_utf8);
                if (name)
                    env->ReleaseStringUTFChars(installed_name, name);
            }
            if (installed_name)
                env->DeleteLocalRef(installed_name);
            env->DeleteLocalRef(path);
        }
    }
    release_emulator_activity(env, activity, activity_class);
}

void remove_custom_driver(const std::string &driver) {
    jobject activity = nullptr;
    jclass activity_class = nullptr;
    JNIEnv *env = get_emulator_activity(activity, activity_class);
    if (!env)
        return;

    const jmethodID method = env->GetMethodID(activity_class, "removeCustomDriverForGui", "(Ljava/lang/String;)Z");
    if (method) {
        jstring name = env->NewStringUTF(driver.c_str());
        if (name) {
            const jboolean removed = env->CallBooleanMethod(activity, method, name);
            if (!env->ExceptionCheck()) {
                if (removed)
                    LOG_INFO("Removed custom driver {}", driver);
                else
                    LOG_ERROR("Failed to remove custom driver {}", driver);
            }
            env->DeleteLocalRef(name);
        }
    }
    release_emulator_activity(env, activity, activity_class);
}

} // namespace
#endif

std::vector<config::RestartRequiredSetting> get_emulator_restart_required_settings(
    const Config::CurrentConfig &before,
    const Config::CurrentConfig &after) {
    const auto changed = config::get_restart_required_settings(before, after);
    std::vector<config::RestartRequiredSetting> emulator_restart_required;
    const bool uses_vulkan = before.backend_renderer == "Vulkan" || after.backend_renderer == "Vulkan";

    for (const auto setting : changed) {
        switch (setting) {
        case config::RestartRequiredSetting::BackendRenderer:
            emulator_restart_required.emplace_back(setting);
            break;
        case config::RestartRequiredSetting::GraphicsDevice:
        case config::RestartRequiredSetting::ValidationLayer:
            if (uses_vulkan)
                emulator_restart_required.emplace_back(setting);
            break;
#ifdef __ANDROID__
        case config::RestartRequiredSetting::CustomDriver:
            if (uses_vulkan)
                emulator_restart_required.emplace_back(setting);
            break;
#endif
        default:
            break;
        }
    }

    return emulator_restart_required;
}

/**
 * @brief Struct used to abstract the code that manages app-specific config files
 *
 * This struct matches in type to the one found in `emuenv.cfg.current_config` and is
 * used to collect the proper values that must be set in `emuenv.cfg.current_config`
 * depending on whether an app-specific config file is being used or not.
 *
 * If an app-specific config file is loaded, then the values in this struct will be
 * set to those of the app-specific config file before getting used to set up `emuenv.cfg.current_config`
 * with those same values. If an app-specific config isn't loaded, then the values in this struct
 * will be set those of the global emulator settings before getting used to set up `emuenv.cfg.current_config`.
 */
static Config::CurrentConfig config;
static int shell_modules_mode = ModulesMode::AUTOMATIC;
static std::vector<std::string> shell_lle_modules;
static int console_region = static_cast<int>(ConsoleRegion::NorthAmerica);
static int ethernet_addr, wifi_addr, dolce_addr, adhoc_addr;
static np::NpCachedMyProfileFile s_cachedMyProfile{};
static constexpr std::string_view DEFAULT_AVATAR_URL = "http://static-resource.np.community.playstation.net/avatar_s/default/DefaultAvatar_s.png";
static_assert(DEFAULT_AVATAR_URL.size() < SCE_NP_AVATAR_URL_MAX_LENGTH);
static std::string myprofile_status;
static bool myprofile_status_is_error = false;

static bool is_valid_profile_user_id(const std::string &user_id) {
    return !user_id.empty() && user_id.find_first_not_of("0123456789") == std::string::npos;
}

static fs::path get_myprofile_path(const EmuEnvState &emuenv) {
    return emuenv.vita_fs_path / "ur0" / "user" / emuenv.io.user_id / "np" / "myprofile.dat";
}

static std::string_view profile_text(const char *data, size_t size) {
    const auto end = std::find(data, data + size, '\0');
    return { data, static_cast<size_t>(end - data) };
}

static void ensure_default_avatar_url() {
    auto &avatar_url = s_cachedMyProfile.avatarUrl;
    if (avatar_url.data[0] != '\0')
        return;

    std::copy(DEFAULT_AVATAR_URL.begin(), DEFAULT_AVATAR_URL.end(), avatar_url.data);
    avatar_url.data[DEFAULT_AVATAR_URL.size()] = '\0';
    avatar_url.term = '\0';
}

static void load_myprofile_editor(EmuEnvState &emuenv) {
    s_cachedMyProfile = {};
    ensure_default_avatar_url();
    myprofile_status.clear();
    myprofile_status_is_error = false;

    if (!is_valid_profile_user_id(emuenv.io.user_id)) {
        myprofile_status = "Select a user before creating a PSN profile.";
        myprofile_status_is_error = true;
        return;
    }

    const auto path = get_myprofile_path(emuenv);
    std::error_code error;
    if (!fs::exists(path, error)) {
        if (error) {
            myprofile_status = fmt::format("Cannot check the user's profile file: {}", error.message());
            myprofile_status_is_error = true;
            LOG_ERROR("{} ({})", myprofile_status, path);
        }
        return;
    }

    const auto file_size = fs::file_size(path, error);
    if (error || file_size != sizeof(np::NpCachedMyProfileFile)) {
        myprofile_status = error ? fmt::format("Cannot read the profile file: {}", error.message()) : "The existing myprofile.dat has an invalid size.";
        myprofile_status_is_error = true;
        LOG_ERROR("{} ({})", myprofile_status, path);
        return;
    }

    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char *>(&s_cachedMyProfile), sizeof(s_cachedMyProfile));
    if (!input || input.gcount() != static_cast<std::streamsize>(sizeof(s_cachedMyProfile))) {
        s_cachedMyProfile = {};
        ensure_default_avatar_url();
        myprofile_status = "Cannot read the existing myprofile.dat.";
        myprofile_status_is_error = true;
        LOG_ERROR("{} ({})", myprofile_status, path);
        return;
    }

    s_cachedMyProfile.onlineId.term = '\0';
    s_cachedMyProfile.avatarUrl.term = '\0';
    ensure_default_avatar_url();
}

static bool is_valid_online_id(std::string_view value) {
    return value.size() >= 3 && value.size() <= 16
        && std::ranges::all_of(value, [](unsigned char character) {
               return (character >= 'A' && character <= 'Z')
                   || (character >= 'a' && character <= 'z')
                   || (character >= '0' && character <= '9')
                   || character == '_' || character == '-';
           });
}

static bool is_valid_profile_url(std::string_view value) {
    if (value.empty())
        return true;
    if (value.size() >= 0x80 || (!value.starts_with("http://") && !value.starts_with("https://")))
        return false;
    return std::ranges::all_of(value, [](unsigned char character) {
        return character >= 0x21 && character <= 0x7E;
    });
}

static ImVec4 profile_color_to_imvec4(std::uint32_t color) {
    constexpr float scale = 1.f / 255.f;
    return ImVec4(
        static_cast<float>((color >> 24) & 0xFF) * scale,
        static_cast<float>((color >> 16) & 0xFF) * scale,
        static_cast<float>((color >> 8) & 0xFF) * scale,
        static_cast<float>(color & 0xFF) * scale);
}

static std::uint32_t imvec4_to_profile_color(const ImVec4 &color) {
    const auto to_byte = [](float channel) {
        return static_cast<std::uint32_t>(channel * 255.f + 0.5f);
    };
    return (to_byte(color.x) << 24)
        | (to_byte(color.y) << 16)
        | (to_byte(color.z) << 8)
        | to_byte(color.w);
}

static bool save_myprofile(EmuEnvState &emuenv) {
    ensure_default_avatar_url();
    const auto online_id = profile_text(reinterpret_cast<const char *>(&s_cachedMyProfile.onlineId), sizeof(s_cachedMyProfile.onlineId.data) + sizeof(s_cachedMyProfile.onlineId.term));
    const auto avatar_url = profile_text(reinterpret_cast<const char *>(&s_cachedMyProfile.avatarUrl), sizeof(s_cachedMyProfile.avatarUrl));
    const auto panel_url = profile_text(s_cachedMyProfile.panelUrl, sizeof(s_cachedMyProfile.panelUrl));
    if (!is_valid_profile_user_id(emuenv.io.user_id)) {
        myprofile_status = "Select a user before creating a PSN profile.";
        myprofile_status_is_error = true;
        return false;
    }
    if (!is_valid_online_id(online_id)) {
        myprofile_status = "Online ID must be 3-16 letters, numbers, underscores, or hyphens.";
        myprofile_status_is_error = true;
        return false;
    }
    if (!is_valid_profile_url(avatar_url) || !is_valid_profile_url(panel_url)) {
        myprofile_status = "Avatar and panel links must be ASCII HTTP(S) URLs shorter than 128 bytes.";
        myprofile_status_is_error = true;
        return false;
    }

    std::fill_n(s_cachedMyProfile.npId.handle.data, sizeof(s_cachedMyProfile.npId.handle.data), '\0');
    std::copy(online_id.begin(), online_id.end(), s_cachedMyProfile.npId.handle.data);
    s_cachedMyProfile.npId.handle.term = '\0';
    s_cachedMyProfile.onlineId.term = '\0';
    s_cachedMyProfile.avatarUrl.term = '\0';
    s_cachedMyProfile.npId.opt.domain[0] = 'a';
    s_cachedMyProfile.npId.opt.domain[1] = '1';
    s_cachedMyProfile.npId.opt.country[0] = 0;
    s_cachedMyProfile.npId.opt.country[1] = 0;
    std::copy_n("psp2", sizeof(s_cachedMyProfile.npId.opt.platformType), s_cachedMyProfile.npId.opt.platformType);
    s_cachedMyProfile.npId.isIdValid = 1;

    auto country = regmgr::get_str_value(emuenv.regmgr, "/CONFIG/NP/", "country");
    while (!country.empty() && country.back() == '\0')
        country.pop_back();
    const bool has_country_code = country.size() >= 2
        && std::isalpha(static_cast<unsigned char>(country[0]))
        && std::isalpha(static_cast<unsigned char>(country[1]));
    if (has_country_code) {
        s_cachedMyProfile.npId.opt.country[0] = static_cast<SceUChar8>(std::tolower(static_cast<unsigned char>(country[0])));
        s_cachedMyProfile.npId.opt.country[1] = static_cast<SceUChar8>(std::tolower(static_cast<unsigned char>(country[1])));
    }

    s_cachedMyProfile.panelType = !panel_url.empty()
        ? np::NP_MANAGER_PANEL_IMAGE
        : (s_cachedMyProfile.panelType == np::NP_MANAGER_PANEL_COLOR || s_cachedMyProfile.panelBgc != 0
                  ? np::NP_MANAGER_PANEL_COLOR
                  : np::NP_MANAGER_PANEL_NONE);

    const auto path = get_myprofile_path(emuenv);
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    if (error) {
        myprofile_status = fmt::format("Cannot create the profile directory: {}", error.message());
        myprofile_status_is_error = true;
        LOG_ERROR("{} ({})", myprofile_status, path.parent_path());
        return false;
    }

    std::random_device random;
    auto temporary = path;
    temporary += fmt::format(".{:08x}{:08x}.tmp", random(), random());
    {
        auto mode = std::ios::binary;
#ifdef __cpp_lib_ios_noreplace
        mode |= std::ios::noreplace;
#endif
        std::ofstream output(temporary, mode);
        if (!output.is_open()) {
            myprofile_status = "Cannot create a temporary myprofile.dat file.";
            myprofile_status_is_error = true;
            LOG_ERROR("{} ({})", myprofile_status, temporary);
            return false;
        }
        output.write(reinterpret_cast<const char *>(&s_cachedMyProfile), sizeof(s_cachedMyProfile));
        output.close();
        if (output.fail()) {
            myprofile_status = "Cannot write the PSN profile.";
            myprofile_status_is_error = true;
            LOG_ERROR("{} ({})", myprofile_status, temporary);
            std::error_code cleanup_error;
            fs::remove(temporary, cleanup_error);
            if (cleanup_error)
                LOG_WARN("Failed to clean up temporary profile file '{}': {}", temporary, cleanup_error.message());
            return false;
        }
    }

    fs::rename(temporary, path, error);
    if (error) {
        myprofile_status = fmt::format("Cannot replace myprofile.dat: {}", error.message());
        myprofile_status_is_error = true;
        LOG_ERROR("{} ({})", myprofile_status, path);
        std::error_code cleanup_error;
        fs::remove(temporary, cleanup_error);
        if (cleanup_error)
            LOG_WARN("Failed to clean up temporary profile file '{}': {}", temporary, cleanup_error.message());
        return false;
    }

    myprofile_status = has_country_code
        ? "myprofile.dat saved for the active user."
        : "myprofile.dat saved with the default a1 prefix; no valid country was found in RegMgr.";
    myprofile_status_is_error = false;
    return true;
}

enum class SettingsDialogSection {
    Core,
    CPU,
    GPU,
    Audio,
    Camera,
    System,
    Shell,
    Emulator,
    Gui,
    Network,
    Debug
};

static SettingsDialogSection current_settings_section = SettingsDialogSection::Core;
static std::vector<std::pair<std::string, bool>> modules;
static std::vector<std::pair<std::string, bool>> shell_modules;

void refresh_modules_list(const EmuEnvState &emuenv) {
    modules = config::get_modules_list(emuenv.vita_fs_path, config.lle_modules);
    shell_modules = config::get_modules_list(emuenv.vita_fs_path, shell_lle_modules);
}

bool has_available_modules() {
    return !modules.empty();
}

static void reset_emulator(GuiState &gui, EmuEnvState &emuenv) {
    gui.theme_preview_loader.reset();
    gui.theme_catalog_loader.reset();
    gui.themes_package.clear();
    gui.theme_preview.clear();
    gui.theme_preview_id.clear();
    gui.configuration_menu.settings_dialog = false;
    gui.vita_area.home_screen = false;

    // Clean and save new config value
    emuenv.cfg.auto_user_login = false;
    emuenv.cfg.user_id.clear();
    emuenv.cfg.set_vita_fs_path(emuenv.vita_fs_path);
    emuenv.io.user_id.clear();
    config::serialize_config(emuenv.cfg, emuenv.cfg.config_path);

    bgm_player::clear_current_bgm();
    const auto process_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    vfs::clear_all_mounts(emuenv.io, process_identity ? process_identity->pid : 0);
    vita_shell::clear_theme();

    refresh_modules_list(emuenv);
    get_sys_apps_title(gui, emuenv);
    get_notice_list(emuenv);
    app::load_app_times(emuenv);
    init_users_avatars(gui, emuenv);
    init_home(gui, emuenv);
}

static void change_emulator_path(GuiState &gui, EmuEnvState &emuenv) {
    fs::path emulator_path{};
    host::dialog::filesystem::Result result = host::dialog::filesystem::pick_folder(emulator_path);

    if (result == host::dialog::filesystem::Result::SUCCESS && emulator_path != emuenv.vita_fs_path) {
        // Refresh the working paths
        gui.theme_preview_loader.reset();
        gui.theme_catalog_loader.reset();
        app::switch_emulator_path(emuenv, emulator_path);

        // TODO: Move app old to new path
        reset_emulator(gui, emuenv);
        LOG_INFO("Successfully moved Vita3K path to: {}", emuenv.vita_fs_path);
    }

    if (result == host::dialog::filesystem::Result::ERROR) {
        LOG_CRITICAL("Error initializing file dialog: {}", host::dialog::filesystem::get_error());
    }
}

static int current_aniso_filter_log, max_aniso_filter_log, audio_backend_idx, current_user_lang;
static std::vector<std::string> list_user_lang;

static constexpr std::array<std::string_view, 20> firmware_apps_paths = {
    "vs0:app/NPXS10000", "vs0:app/NPXS10001", "vs0:app/NPXS10002",
    "vs0:app/NPXS10003", "vs0:app/NPXS10006", "vs0:app/NPXS10008",
    "vs0:app/NPXS10010", "vs0:app/NPXS10012", "vs0:app/NPXS10013",
    "vs0:app/NPXS10014", "vs0:app/NPXS10018", "vs0:app/NPXS10021",
    "vs0:app/NPXS10026", "vs0:app/NPXS10031", "vs0:app/NPXS10072",
    "vs0:app/NPXS10078", "vs0:app/NPXS10091", "vs0:app/NPXS10094",
    "vs0:app/NPXS10095", "vs0:app/NPXS10098"
};

static std::vector<std::pair<std::string, std::string>> fw_apps;
static std::vector<std::string> current_fw_apps;
static bool firmware_apps_refresh_pending = false;
static std::string settings_save_error;

static void get_firmware_apps_title(EmuEnvState &emuenv) {
    current_fw_apps = emuenv.cfg.firmware_apps;
    std::erase_if(current_fw_apps, [](const std::string &path) { return path.starts_with("pd0:app/"); });
    fw_apps.clear();
    for (const auto app_path : firmware_apps_paths) {
        vfs::FileBuffer param;
        sfo::SfoAppInfo app_info;
        if (vfs::read_app_file(param, emuenv.vita_fs_path, std::string(app_path), "sce_sys/param.sfo")
            && sfo::get_param_info(app_info, param, emuenv.cfg.sys_lang) && !app_info.app_title.empty())
            fw_apps.emplace_back(app_path, app_info.app_title);
    }

    std::sort(fw_apps.begin(), fw_apps.end(), [](const auto &a, const auto &b) {
        const bool a_selected = vector_utils::contains(current_fw_apps, a.first);
        const bool b_selected = vector_utils::contains(current_fw_apps, b.first);
        return a_selected != b_selected ? a_selected : a.second < b.second;
    });
}

/** Initialize the dialog draft from the global or app-specific configuration. */
void init_config(GuiState &gui, EmuEnvState &emuenv, const std::string &app_path) {
    Config config_copy;
    config_copy = emuenv.cfg;
    config::set_current_config(config_copy, emuenv.config_path, app_path);
    config = config_copy.current_config;
    shell_modules_mode = emuenv.cfg.shell_modules_mode;
    shell_lle_modules = emuenv.cfg.shell_lle_modules;
    console_region = emuenv.cfg.console_region;
    ethernet_addr = emuenv.cfg.ethernet_addr;
    wifi_addr = emuenv.cfg.wifi_addr;
    dolce_addr = emuenv.cfg.dolce_addr;
    adhoc_addr = emuenv.cfg.adhoc_addr;
    load_myprofile_editor(emuenv);

    list_user_lang.clear();
    const auto get_list_user_lang = [&](const fs::path &path) {
        for (const auto &lang : fs::directory_iterator(path / "lang/user")) {
            if (lang.path().extension() == ".xml") {
                const auto lang_file_name = lang.path().filename().replace_extension().string();
                list_user_lang.push_back(lang_file_name);
            }
        }
    };

#ifndef __ANDROID__
    get_list_user_lang(emuenv.static_assets_path);
    if (emuenv.static_assets_path != emuenv.shared_path)
        get_list_user_lang(emuenv.shared_path);
#else
    list_user_lang.insert(list_user_lang.end(), { "id", "ms", "ua" });
#endif

    current_user_lang = emuenv.cfg.user_lang.empty() ? 0 : (vector_utils::find_index(list_user_lang, emuenv.cfg.user_lang) + 1);

    get_firmware_apps_title(emuenv);
    refresh_modules_list(emuenv);
    current_aniso_filter_log = static_cast<int>(log2f(static_cast<float>(config.anisotropic_filtering)));
    max_aniso_filter_log = static_cast<int>(log2f(static_cast<float>(emuenv.renderer->get_max_anisotropic_filtering())));
    audio_backend_idx = (config.audio_backend == "SDL") ? 0 : 1;
    emuenv.app_path = app_path;
    gui.vita_area.home_screen = false;
    gui.vita_area.information_bar = true;
}

static bool save_config(GuiState &gui, EmuEnvState &emuenv, app::SettingsCommitResult &result) {
    settings_save_error.clear();
    if (gui.apps_list_scan_running.exchange(true)) {
        settings_save_error = "The application list is being refreshed. Please try saving again.";
        return false;
    }
    struct ScanGuard {
        GuiState &gui;
        ~ScanGuard() { gui.apps_list_scan_running = false; }
    } scan_guard{ gui };

    const auto previous_fw_apps = emuenv.cfg.firmware_apps;
    const bool firmware_apps_changed = previous_fw_apps != current_fw_apps;
    Config desired_cfg;
    desired_cfg = emuenv.cfg;
    desired_cfg.current_config = config;
    desired_cfg.ethernet_addr = ethernet_addr;
    desired_cfg.wifi_addr = wifi_addr;
    desired_cfg.dolce_addr = dolce_addr;

    const auto scope_app_path = gui.configuration_menu.custom_settings_dialog ? emuenv.app_path : std::string{};
    if (scope_app_path.empty()) {
        config::copy_current_config_to_global(desired_cfg);
        desired_cfg.shell_modules_mode = shell_modules_mode;
        desired_cfg.shell_lle_modules = shell_lle_modules;
        desired_cfg.console_region = console_region;
        desired_cfg.adhoc_addr = adhoc_addr;
    }

    try {
        const bool had_custom_config = !scope_app_path.empty() && config::has_custom_config(emuenv.config_path, scope_app_path);
        if (!scope_app_path.empty() && !config::save_custom_config(config, emuenv.config_path, scope_app_path)) {
            settings_save_error = "Could not save the application settings.";
            LOG_ERROR("{}", settings_save_error);
            return false;
        }

        result = app::commit_settings(emuenv, desired_cfg, scope_app_path);
#ifdef TRACY_ENABLE
        if (result.runtime_settings_applied) {
            for (const auto &module : tracy_module_utils::get_available_module_names())
                tracy_module_utils::set_tracy_active(module, vector_utils::contains(emuenv.cfg.current_config.tracy_advanced_profiling_modules, module));
        }
#endif
        if (!scope_app_path.empty())
            result.custom_config_created = !had_custom_config;
        emuenv.cfg.firmware_apps = current_fw_apps;
        if (config::serialize_config(emuenv.cfg, emuenv.cfg.config_path) != Success) {
            emuenv.cfg.firmware_apps = previous_fw_apps;
            settings_save_error = "Could not save the emulator settings. Some other changes may have been applied.";
            LOG_ERROR("{}", settings_save_error);
            return false;
        }
    } catch (const std::exception &e) {
        emuenv.cfg.firmware_apps = previous_fw_apps;
        settings_save_error = "Could not save the settings. Some changes may have been applied; check the log.";
        LOG_ERROR("{}: {}", settings_save_error, e.what());
        return false;
    }

    firmware_apps_refresh_pending |= firmware_apps_changed;
    if (firmware_apps_refresh_pending) {
        try {
            std::vector<std::string> added_paths;
            if (!app::update_firmware_apps(emuenv, added_paths)) {
                settings_save_error = "Settings were saved, but the application list could not be refreshed. Please retry.";
                LOG_ERROR("{}", settings_save_error);
                return false;
            }
            for (const auto &path : added_paths)
                init_app_icon(gui, emuenv, path);
            gui.app_selector.is_app_list_sorted = false;
            firmware_apps_refresh_pending = false;
        } catch (const std::exception &e) {
            settings_save_error = "Settings were saved, but the application list could not be refreshed. Please retry.";
            LOG_ERROR("{}: {}", settings_save_error, e.what());
            return false;
        }
    }

    if (result.runtime_settings_applied && emuenv.renderer) {
        emuenv.renderer->set_stretch_display(emuenv.cfg.current_config.stretch_the_display_area);
        emuenv.renderer->stretch_hd_pixel_perfect(emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect);
    }

    bgm_player::set_bgm_volume(emuenv.cfg.bgm_volume);
    return true;
}

static std::vector<const char *> cameras_list(2);
static const std::vector<const char *> *get_cameras_list(LangState::SettingsDialog &lang) {
    // set on every frame in case of lang changes
    cameras_list[0] = lang.camera["solid_color"].c_str();
    cameras_list[1] = lang.camera["static_image"].c_str();
    static bool camera_list_initialised = false;
    if (!camera_list_initialised) {
        int cameras_count = 0;
        auto sdl_cameras = SDL_GetCameras(&cameras_count);
        for (int i = 0; i < cameras_count; i++) {
            cameras_list.push_back(SDL_GetCameraName(sdl_cameras[i]));
        }
        SDL_free(sdl_cameras);
        camera_list_initialised = true;
    }
    return &cameras_list;
}

static int get_camera_index_by_name(const char *camera_name) {
    for (size_t i = 2; i < cameras_list.size(); ++i) {
        if (strcmp(cameras_list[i], camera_name) == 0) {
            return static_cast<int>(i - 2);
        }
    }
    return -1;
}

static int get_camera_combobox_index(int camera_type, const std::string &camera_id) {
    if (camera_type >= 2) {
        int camera_index = get_camera_index_by_name(camera_id.c_str());
        if (camera_index >= 0) {
            camera_type = camera_index + 2;
        } else {
            camera_type = 0; // Default to solid color if camera not found
        }
    }
    return camera_type;
}

void draw_settings_dialog(GuiState &gui, EmuEnvState &emuenv) {
    auto &user = emuenv.app.user_list.users[emuenv.io.user_id];
    const ImVec2 VIEWPORT_POS(sdl::get_viewport().logical_x, sdl::get_viewport().logical_y);
    const ImVec2 VIEWPORT_SIZE(sdl::get_viewport().logical_width, sdl::get_viewport().logical_height);
    const auto RES_SCALE = ImVec2(sdl::get_viewport().scale_x, sdl::get_viewport().scale_y);
    const auto SCALE = ImVec2(RES_SCALE.x * sdl::get_viewport().manual_dpi_scale,
        RES_SCALE.y * sdl::get_viewport().manual_dpi_scale);

    auto &lang = gui.lang.settings_dialog;
    auto &common = gui.lang.common.main;
    auto &firmware_font = gui.lang.install_dialog.firmware_install;

    const auto INFORMATION_BAR_HEIGHT = 32.f * SCALE.y;

    const ImVec2 WINDOW_POS(VIEWPORT_POS.x, VIEWPORT_POS.y + INFORMATION_BAR_HEIGHT);
    const ImVec2 WINDOW_SIZE(VIEWPORT_SIZE.x, VIEWPORT_SIZE.y - INFORMATION_BAR_HEIGHT);
    ImGui::SetNextWindowPos(WINDOW_POS, ImGuiCond_Always);
    ImGui::SetNextWindowSize(WINDOW_SIZE, ImGuiCond_Always);
    const auto is_custom_config = gui.configuration_menu.custom_settings_dialog;
    auto &show_settings_dialog = is_custom_config ? gui.configuration_menu.custom_settings_dialog : gui.configuration_menu.settings_dialog;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    constexpr auto flags = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("##settings", &show_settings_dialog, flags);
    ImGui::PopStyleVar();

    constexpr auto BG_PATH = "NPXS10015";
    const auto draw_list = ImGui::GetWindowDrawList();
    const ImVec2 BG_POS_MAX(VIEWPORT_POS.x + VIEWPORT_SIZE.x, VIEWPORT_POS.y + VIEWPORT_SIZE.y);
    if (gui.apps_background.contains(BG_PATH))
        draw_list->AddImage(gui.apps_background[BG_PATH], VIEWPORT_POS, BG_POS_MAX);
    else
        draw_list->AddRectFilled(VIEWPORT_POS, BG_POS_MAX, IM_COL32(36.f, 120.f, 12.f, 255.f), 0.f, ImDrawFlags_RoundCornersAll);

    const auto TITLE_BAR_HEIGHT = 64.f * SCALE.y;
    ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
    const auto settings_str = lang.main_window["title"];
    const auto title_text_width = ImGui::CalcTextSize(settings_str.c_str());
    ImGui::SetCursorPosY((TITLE_BAR_HEIGHT - title_text_width.y) / 2.f);
    const auto app = get_app_index(gui, emuenv, emuenv.app_path);
    TextColoredCentered(GUI_COLOR_TEXT_TITLE, (is_custom_config && app ? fmt::format("{}: {} [{}]", settings_str, app->title, fs::path(emuenv.app_path).stem().string()) : settings_str).c_str());
    ImGui::SetCursorPosY(TITLE_BAR_HEIGHT);
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.f);

    const auto BUTTON_SIZE = ImVec2(240.f * SCALE.x, 44.f * SCALE.y);
    const float sidebar_width = 190.f * SCALE.x;
    const float sidebar_item_height = 38.f * SCALE.y;
    const float sidebar_item_spacing = 6.f * SCALE.y;

    const ImVec4 BASE_COLOR(0.70f, 0.90f, 1.00f, 0.20f);
    const ImVec4 HOVERED_COLOR(0.78f, 0.94f, 1.00f, 0.30f);
    const ImVec4 ACTIVE_COLOR(0.62f, 0.86f, 1.00f, 0.38f);

    const auto draw_settings_section_button = [&](const char *label, const SettingsDialogSection section) {
        const bool is_selected = current_settings_section == section;
        ImGui::PushID(static_cast<int>(section));
        ImGui::PushStyleColor(ImGuiCol_Text, is_selected ? GUI_COLOR_TEXT_TITLE : GUI_COLOR_TEXT);
        if (is_selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.78f, 0.95f, 1.00f, 0.28f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.84f, 0.97f, 1.00f, 0.36f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.70f, 0.90f, 1.00f, 0.42f));
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, BASE_COLOR);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, HOVERED_COLOR);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ACTIVE_COLOR);
        }
        if (ImGui::Button(label, ImVec2(-1.f, sidebar_item_height)))
            current_settings_section = section;
        ImGui::PopStyleColor(4);
        ImGui::PopID();
    };

    ImGui::SetCursorPosY(TITLE_BAR_HEIGHT);
    const auto CONTENT_HEIGHT = WINDOW_SIZE.y - (TITLE_BAR_HEIGHT * 2.f);
    const float ROUNDED_SIZE = 8.f * SCALE.x;

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ROUNDED_SIZE);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.f * SCALE.x);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, ROUNDED_SIZE);

    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.92f, 0.97f, 1.00f, 0.42f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, HOVERED_COLOR);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ACTIVE_COLOR);
    ImGui::PushStyleColor(ImGuiCol_Button, BASE_COLOR);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.10f, 0.16f, 0.18f, 0.12f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, BASE_COLOR);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, HOVERED_COLOR);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ACTIVE_COLOR);

    ImGui::BeginChild("##settings_sections", ImVec2(sidebar_width, CONTENT_HEIGHT), 1, flags);
    ImGui::SetWindowFontScale(0.85f * RES_SCALE.x);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, sidebar_item_spacing));
    draw_settings_section_button(lang.core["title"].c_str(), SettingsDialogSection::Core);
    draw_settings_section_button("CPU", SettingsDialogSection::CPU);
    draw_settings_section_button("GPU", SettingsDialogSection::GPU);
    draw_settings_section_button(lang.audio["title"].c_str(), SettingsDialogSection::Audio);
    draw_settings_section_button(lang.camera["title"].c_str(), SettingsDialogSection::Camera);
    draw_settings_section_button(lang.system["title"].c_str(), SettingsDialogSection::System);
    draw_settings_section_button(gui.lang.app_context.shell["title"].c_str(), SettingsDialogSection::Shell);
    draw_settings_section_button(lang.emulator["title"].c_str(), SettingsDialogSection::Emulator);
    draw_settings_section_button(lang.gui["title"].c_str(), SettingsDialogSection::Gui);
    draw_settings_section_button(lang.network["title"].c_str(), SettingsDialogSection::Network);
    draw_settings_section_button(gui.lang.main_menubar.debug["title"].c_str(), SettingsDialogSection::Debug);
    ImGui::ScrollWhenDragging();
    ImGui::PopStyleVar();
    ImGui::EndChild();

    const ImVec2 CONTENT_SIZE = ImVec2(VIEWPORT_SIZE.x - sidebar_width, CONTENT_HEIGHT);
    ImGui::SameLine(0.f, 0.f);
    ImGui::BeginChild("##settings_content", CONTENT_SIZE, 1, flags);
    ImGui::SetWindowFontScale(0.85f * RES_SCALE.x);

    switch (current_settings_section) {
    case SettingsDialogSection::Core: {
        ImGui::Spacing();
        if (!modules.empty()) {
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang.core["modules_mode"].c_str());
            ImGui::Spacing();
            ImGui::RadioButton(lang.core["automatic"].c_str(), &config.modules_mode, 0);
            SetTooltipEx(lang.core["automatic_description"].c_str());
            ImGui::SameLine();
            ImGui::RadioButton(lang.core["auto_manual"].c_str(), &config.modules_mode, 1);
            SetTooltipEx(lang.core["auto_manual_description"].c_str());
            ImGui::SameLine();
            ImGui::RadioButton(lang.core["manual"].c_str(), &config.modules_mode, 2);
            SetTooltipEx(lang.core["manual_description"].c_str());
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang.core["modules_list"].c_str());
            SetTooltipEx(lang.core["select_modules"].c_str());
            ImGui::Spacing();
            ImGui::PushItemWidth(260 * SCALE.x);
            if (ImGui::BeginListBox("##modules_list", { 0.0f, ImGui::GetTextLineHeightWithSpacing() * 8.25f + ImGui::GetStyle().FramePadding.y * 2.0f })) {
                for (auto &m : modules) {
                    const auto module = std::find(config.lle_modules.begin(), config.lle_modules.end(), m.first);
                    const bool module_existed = (module != config.lle_modules.end());
                    if (!gui.module_search_bar.PassFilter(m.first.c_str()))
                        continue;
                    if (ImGui::Selectable(m.first.c_str(), &m.second, config.modules_mode == ModulesMode::AUTOMATIC ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None)) {
                        if (module_existed)
                            config.lle_modules.erase(module);
                        else
                            config.lle_modules.push_back(m.first);
                    }
                    ImGui::ScrollWhenDragging();
                }
                ImGui::EndListBox();
            }
            ImGui::PopItemWidth();
            ImGui::Spacing();
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.core["search_modules"].c_str());
            gui.module_search_bar.Draw("##module_search_bar", 260 * SCALE.x);
            ImGui::Spacing();
            if (ImGui::Button(lang.core["clear_list"].c_str())) {
                config.lle_modules.clear();
                for (auto &m : modules)
                    m.second = false;
            }
            ImGui::SameLine();
        } else {
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.core["no_modules"].c_str());
            if (ImGui::Button(gui.lang.welcome["download_firmware"].c_str()))
                get_firmware_file(emuenv);
        }
        if (ImGui::Button(lang.core["refresh_list"].c_str()))
            refresh_modules_list(emuenv);
        break;
    }
    case SettingsDialogSection::CPU: {
        ImGui::Spacing();
        ImGui::Checkbox(lang.cpu["cpu_opt"].c_str(), &config.cpu_opt);
        SetTooltipEx(lang.cpu["cpu_opt_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.cpu["cpu_fastmem"].c_str(), &config.cpu_fastmem);
        SetTooltipEx(lang.cpu["cpu_fastmem_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.cpu["thread_scheduler"].c_str(), &config.thread_scheduler);
        SetTooltipEx(lang.cpu["thread_scheduler_description"].c_str());
        break;
    }
    case SettingsDialogSection::GPU: {
        ImGui::Spacing();

#ifdef __APPLE__
        ImGui::BeginDisabled();
#endif
        static const char *LIST_BACKEND_RENDERER[] = { "OpenGL", "Vulkan" };
        if (ImGui::Combo(lang.gpu["backend_renderer"].c_str(), reinterpret_cast<int *>(&emuenv.backend_renderer), LIST_BACKEND_RENDERER, IM_ARRAYSIZE(LIST_BACKEND_RENDERER)))
            config.backend_renderer = LIST_BACKEND_RENDERER[static_cast<int>(emuenv.backend_renderer)];
        SetTooltipEx(lang.gpu["select_backend_renderer"].c_str());
#ifdef __APPLE__
        ImGui::EndDisabled();
#else
        ImGui::Spacing();
#endif

        const bool is_vulkan = (emuenv.backend_renderer == renderer::Backend::Vulkan);
        const bool is_ingame = !emuenv.io.title_id.empty();
        const bool is_renderer_changed = (emuenv.backend_renderer != emuenv.renderer->current_backend);
        if (is_vulkan && !is_renderer_changed) {
#ifdef __ANDROID__
            const bool supports_custom_drivers = android_driver::support_custom_drivers();
            static std::vector<std::string> custom_driver_names;
            static bool custom_driver_names_loaded = false;
            if (supports_custom_drivers && !custom_driver_names_loaded) {
                custom_driver_names = get_custom_drivers();
                custom_driver_names_loaded = true;
            }
#endif

            std::vector<std::string> gpu_list_str;
            int selected_gpu_index = config.gpu_idx;
#ifdef __ANDROID__
            if (supports_custom_drivers) {
                gpu_list_str.push_back(lang.gpu["default_custom_driver"]);
                gpu_list_str.insert(gpu_list_str.end(), custom_driver_names.begin(), custom_driver_names.end());
                selected_gpu_index = 0;
                if (!config.custom_driver_name.empty()) {
                    const auto driver = std::find(custom_driver_names.begin(), custom_driver_names.end(), config.custom_driver_name);
                    selected_gpu_index = static_cast<int>(std::distance(custom_driver_names.begin(), driver)) + 1;
                    if (driver == custom_driver_names.end())
                        gpu_list_str.push_back(config.custom_driver_name);
                }
            } else
#endif
                gpu_list_str = emuenv.vulkan_device_info ? emuenv.vulkan_device_info->gpu_names : std::vector<std::string>{};

            if (!gpu_list_str.empty())
                selected_gpu_index = std::clamp(selected_gpu_index, 0, static_cast<int>(gpu_list_str.size()) - 1);

            // must convert to a vector of char*
            std::vector<const char *> gpu_list;
            for (const auto &gpu : gpu_list_str)
                gpu_list.push_back(gpu.c_str());
#ifdef __ANDROID__
            if (!supports_custom_drivers && gpu_list.size() == 2) {
                ImGui::LabelText(lang.gpu["gpu"].c_str(), "%s", gpu_list[1]);
            } else if (ImGui::Combo(lang.gpu["gpu"].c_str(), &selected_gpu_index, gpu_list.data(), static_cast<int>(gpu_list.size()))) {
                if (supports_custom_drivers) {
                    config.custom_driver_name = selected_gpu_index == 0 ? "" : gpu_list_str[selected_gpu_index];
                    config.gpu_idx = 0;
                } else {
                    config.gpu_idx = selected_gpu_index;
                }
            }
#else
            config.gpu_idx = selected_gpu_index;
            ImGui::Combo(lang.gpu["gpu"].c_str(), &config.gpu_idx, gpu_list.data(), static_cast<int>(gpu_list.size()));
#endif
            SetTooltipEx(lang.gpu["select_gpu"].c_str());

#ifdef __ANDROID__
            if (supports_custom_drivers) {
                if (ImGui::Button(lang.gpu["add_custom_driver"].c_str())) {
                    add_custom_driver();
                    custom_driver_names = get_custom_drivers();
                    config.gpu_idx = 0;
                    config.custom_driver_name = "";
                }

                ImGui::SameLine();
                if (ImGui::Button(lang.gpu["download_custom_driver"].c_str()))
                    open_path("https://github.com/K11MCH1/AdrenoToolsDrivers/releases/");

                if (!config.custom_driver_name.empty()) {
                    ImGui::SameLine();
                    if (ImGui::Button(lang.gpu["remove_custom_driver"].c_str())) {
                        remove_custom_driver(config.custom_driver_name);
                        config.gpu_idx = 0;
                        config.custom_driver_name = "";
                        custom_driver_names = get_custom_drivers();
                    }
                }
            }
#endif

            if (is_ingame)
                ImGui::BeginDisabled();

            const char *LIST_RENDERER_ACCURACY[] = { lang.gpu["standard"].c_str(), lang.gpu["high"].c_str() };
            int is_high_accuracy = static_cast<int>(config.high_accuracy);
            ImGui::Combo(lang.gpu["renderer_accuracy"].c_str(), &is_high_accuracy, LIST_RENDERER_ACCURACY, IM_ARRAYSIZE(LIST_RENDERER_ACCURACY));
            config.high_accuracy = static_cast<bool>(is_high_accuracy);

            if (is_ingame)
                ImGui::EndDisabled();
        } else if (!is_vulkan) {
            ImGui::Checkbox(lang.gpu["v_sync"].c_str(), &config.v_sync);
            SetTooltipEx(lang.gpu["v_sync_description"].c_str());
            ImGui::SameLine();
        }
        bool has_surface_sync = !is_vulkan || (emuenv.renderer->supported_mapping_methods_mask > 1);
#ifdef __ANDROID__
        has_surface_sync &= is_vulkan;
#endif

        const bool has_integer_multiplier = static_cast<int>(config.resolution_multiplier * 4.0f) % 4 == 0;
        // OpenGL does not support surface sync with a non-integer resolution multiplier
        if (!is_vulkan && !has_integer_multiplier)
            has_surface_sync = false;

        if (!has_surface_sync)
            config.disable_surface_sync = true;

        if (has_surface_sync) {
            // surface sync is supported on vulkan only when memory mapping is enabled
            ImGui::Checkbox(lang.gpu["disable_surface_sync"].c_str(), &config.disable_surface_sync);
            SetTooltipEx(lang.gpu["surface_sync_description"].c_str());

            if (is_vulkan)
                ImGui::SameLine();
        }

        if (is_vulkan) {
            ImGui::Checkbox(lang.gpu["async_pipeline_compilation"].c_str(), &config.async_pipeline_compilation);
            SetTooltipEx(lang.gpu["async_pipeline_compilation_description"].c_str());
        }

        // Screen Filter
        ImGui::Spacing();
        int curr_filter = 0;
        const std::array<const char *, 5> possible_filters = {
            lang.gpu["nearest"].c_str(),
            lang.gpu["bilinear"].c_str(),
            lang.gpu["bicubic"].c_str(),
            "FXAA",
            "FSR"
        };
        const int filters_available = emuenv.renderer->get_supported_filters();
        std::vector<const char *> filters;
        for (int i = 0; i < possible_filters.size(); i++) {
            if (config.screen_filter == possible_filters[i])
                curr_filter = filters.size();

            if ((1 << i) & filters_available)
                filters.push_back(possible_filters[i]);
        }

        if (ImGui::Combo(lang.gpu["screen_filter"].c_str(), &curr_filter, filters.data(), filters.size()))
            config.screen_filter = filters[curr_filter];
        SetTooltipEx(lang.gpu["screen_filter_description"].c_str());

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Resolution Upscaling
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.gpu["internal_resolution_upscaling"].c_str());
        ImGui::Spacing();
        ImGui::PushID("Res scal");
        if (config.resolution_multiplier == 0.5f)
            ImGui::BeginDisabled();
        if (ImGui::Button("<", ImVec2(20.f * SCALE.x, 0)))
            config.resolution_multiplier -= 0.25f;
        if (config.resolution_multiplier == 0.5f)
            ImGui::EndDisabled();
        ImGui::SameLine(0, 5.f * SCALE.x);
        ImGui::PushItemWidth(-100.f * SCALE.x);
        int slider_position = static_cast<int>(config.resolution_multiplier * 4);
        if (ImGui::SliderInt("##res_scal", &slider_position, 2, 32, fmt::format("{}x", config.resolution_multiplier).c_str(), ImGuiSliderFlags_None)) {
            config.resolution_multiplier = static_cast<float>(slider_position) / 4.0f;
            if (config.resolution_multiplier != 1.0f && !is_vulkan)
                config.disable_surface_sync = true;
        }
        ImGui::PopItemWidth();
        SetTooltipEx(lang.gpu["internal_resolution_upscaling_description"].c_str());
        ImGui::SameLine(0, 5 * SCALE.x);
        if (config.resolution_multiplier == 8.0f)
            ImGui::BeginDisabled();
        if (ImGui::Button(">", ImVec2(20.f * SCALE.x, 0)))
            config.resolution_multiplier += 0.25f;
        if (config.resolution_multiplier == 8.0f)
            ImGui::EndDisabled();
        ImGui::SameLine();
        if ((config.resolution_multiplier == 1.0f) && !config.disable_surface_sync)
            ImGui::BeginDisabled();
        if (ImGui::Button(lang.gpu["reset"].c_str(), ImVec2(60.f * SCALE.x, 0)))
            config.resolution_multiplier = 1.0f;

        if ((config.resolution_multiplier == 1.0f) && !config.disable_surface_sync)
            ImGui::EndDisabled();
        ImGui::Spacing();
        const auto res_scal = fmt::format("{}x{}", static_cast<int>(960 * config.resolution_multiplier), static_cast<int>(544 * config.resolution_multiplier));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() / 2.f) - (ImGui::CalcTextSize(res_scal.c_str()).x / 2.f) - (35.f * SCALE.x));
        ImGui::Text("%s", res_scal.c_str());
        ImGui::PopID();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Anisotropic Filtering
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.gpu["anisotropic_filtering"].c_str());
        ImGui::Spacing();
        ImGui::PushID("Aniso filter");
        if (config.anisotropic_filtering == 1)
            ImGui::BeginDisabled();
        if (ImGui::Button("<", ImVec2(20.f * SCALE.x, 0)))
            config.anisotropic_filtering = 1 << --current_aniso_filter_log;
        if (config.anisotropic_filtering == 1)
            ImGui::EndDisabled();
        ImGui::SameLine(0, 5 * SCALE.x);
        ImGui::PushItemWidth(-100.f * SCALE.x);
        if (ImGui::SliderInt("##aniso_filter", &current_aniso_filter_log, 0, max_aniso_filter_log, fmt::format("{}x", config.anisotropic_filtering).c_str()))
            config.anisotropic_filtering = 1 << current_aniso_filter_log;
        ImGui::PopItemWidth();
        SetTooltipEx(lang.gpu["anisotropic_filtering_description"].c_str());
        ImGui::SameLine(0, 5 * SCALE.x);
        if (current_aniso_filter_log == max_aniso_filter_log)
            ImGui::BeginDisabled();
        if (ImGui::Button(">", ImVec2(20.f * SCALE.x, 0)))
            config.anisotropic_filtering = 1 << ++current_aniso_filter_log;
        if (current_aniso_filter_log == max_aniso_filter_log)
            ImGui::EndDisabled();
        ImGui::SameLine();
        if (config.anisotropic_filtering == 1)
            ImGui::BeginDisabled();
        if (ImGui::Button(lang.gpu["reset"].c_str(), ImVec2(60.f * SCALE.x, 0))) {
            config.anisotropic_filtering = 1;
            current_aniso_filter_log = 0;
        }
        if (config.anisotropic_filtering == 1)
            ImGui::EndDisabled();
        ImGui::PopID();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Texture Replacement
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.gpu["texture_replacement"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.gpu["export_textures"].c_str(), &config.export_textures);
        ImGui::SameLine();
        ImGui::Checkbox(lang.gpu["import_textures"].c_str(), &config.import_textures);

        static const char *export_formats[] = { "PNG", "DDS" };
        int export_format_pos = config.export_as_png ? 0 : 1;
        if (ImGui::Combo(lang.gpu["texture_exporting_format"].c_str(), &export_format_pos, export_formats, IM_ARRAYSIZE(export_formats)))
            config.export_as_png = export_format_pos == 0;

        // VBlank Rate
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.gpu["vblank_rate"].c_str());
        ImGui::Spacing();
        const bool can_change_vblank_rate = is_custom_config && !emuenv.app_path.empty();
        if (!can_change_vblank_rate)
            ImGui::BeginDisabled();
        bool follow_screen_refresh = config.vblank_rate <= 0;
        int vblank_rate = std::clamp(config.vblank_rate > 0 ? config.vblank_rate : DisplayState::MIN_VBLANK_RATE,
            DisplayState::MIN_VBLANK_RATE, DisplayState::MAX_VBLANK_RATE);
        if (!follow_screen_refresh)
            config.vblank_rate = vblank_rate;
        if (ImGui::Checkbox(lang.gpu["vblank_rate_follow_screen"].c_str(), &follow_screen_refresh))
            config.vblank_rate = follow_screen_refresh ? 0 : vblank_rate;
        SetTooltipEx(lang.gpu["vblank_rate_description"].c_str());
        if (follow_screen_refresh)
            ImGui::BeginDisabled();
        ImGui::PushItemWidth(-100.f * SCALE.x);
        if (ImGui::SliderInt("##vblank_rate", &vblank_rate, DisplayState::MIN_VBLANK_RATE,
                DisplayState::MAX_VBLANK_RATE, fmt::format("{} Hz", vblank_rate).c_str()))
            config.vblank_rate = vblank_rate;
        ImGui::PopItemWidth();
        if (follow_screen_refresh)
            ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(lang.gpu["reset"].c_str(), ImVec2(60.f * SCALE.x, 0))) {
            follow_screen_refresh = false;
            config.vblank_rate = DisplayState::MIN_VBLANK_RATE;
        }
        if (!can_change_vblank_rate)
            ImGui::EndDisabled();

        if (emuenv.renderer->supported_mapping_methods_mask > 1 && !is_renderer_changed) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            if (is_ingame)
                ImGui::BeginDisabled();

            std::vector<const char *> mapping_methods_strings = {
                lang.gpu["disabled"].c_str(),
                lang.gpu["double_buffer"].c_str(),
                lang.gpu["external_host"].c_str(),
                lang.gpu["page_table"].c_str(),
                lang.gpu["native_buffer"].c_str()
            };
            std::vector<std::string_view> mapping_methods_indexes = {
                "disabled",
                "double-buffer",
                "external-host",
                "page-table",
                "native-buffer"
            };

            // only get the mapping methods that are available on this GPU
            int list_pos = 0;
            for (int i = 0; i < 5; i++) {
                if ((1 << i) & emuenv.renderer->supported_mapping_methods_mask) {
                    list_pos++;
                } else {
                    mapping_methods_strings.erase(mapping_methods_strings.begin() + list_pos);
                    mapping_methods_indexes.erase(mapping_methods_indexes.begin() + list_pos);
                }
            }

            static int current_mapping = std::find(mapping_methods_indexes.begin(), mapping_methods_indexes.end(), config.memory_mapping) - mapping_methods_indexes.begin();
            if (ImGui::Combo(lang.gpu["mapping_method"].c_str(), &current_mapping, mapping_methods_strings.data(), mapping_methods_strings.size())) {
                config.memory_mapping = mapping_methods_indexes[current_mapping];
            }
            SetTooltipEx(lang.gpu["mapping_method_description"].c_str());

            if (is_ingame)
                ImGui::EndDisabled();
        }

#ifdef __ANDROID__
        if (android_driver::support_custom_drivers()) {
            ImGui::Spacing();
            ImGui::Checkbox(lang.gpu["turbo_mode"].c_str(), &emuenv.cfg.turbo_mode);
            SetTooltipEx(lang.gpu["turbo_mode_description"].c_str());
        }
#endif

        // Shaders
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.gpu["shaders"].c_str());
        ImGui::Spacing();
        if (!is_vulkan) {
            ImGui::Checkbox(lang.gpu["shader_cache"].c_str(), &config.shader_cache);
            SetTooltipEx(lang.gpu["shader_cache_description"].c_str());
        }
        if (emuenv.renderer->features.spirv_shader) {
            ImGui::SameLine();
            ImGui::Checkbox(lang.gpu["spirv_shader"].c_str(), &config.spirv_shader);
            SetTooltipEx(lang.gpu["spirv_shader_description"].c_str());
        }
        const auto shaders_cache_path{ emuenv.cache_path / "shaders" };
        if (fs::exists(shaders_cache_path) && !fs::is_empty(shaders_cache_path)) {
            ImGui::Spacing();
            if (ImGui::Button(lang.gpu["clean_shaders"].c_str())) {
                fs::remove_all(shaders_cache_path);
                fs::remove_all(emuenv.cache_path / "shaderlog");
                fs::remove_all(emuenv.log_path / "shaderlog");
            }
        }

        break;
    }

    case SettingsDialogSection::Audio: {
        ImGui::Spacing();
        if (!emuenv.io.app_path.empty())
            ImGui::BeginDisabled();
        static const char *LIST_BACKEND_AUDIO[] = { "SDL", "Cubeb" };
        if (ImGui::Combo(lang.audio["audio_backend"].c_str(), &audio_backend_idx, LIST_BACKEND_AUDIO, IM_ARRAYSIZE(LIST_BACKEND_AUDIO)))
            config.audio_backend = LIST_BACKEND_AUDIO[audio_backend_idx];
        SetTooltipEx(lang.audio["select_audio_backend"].c_str());
        if (!emuenv.io.app_path.empty())
            ImGui::EndDisabled();
        ImGui::Spacing();
        ImGui::SliderInt(lang.audio["audio_volume"].c_str(), &config.audio_volume, 0, 100, "%d %%", ImGuiSliderFlags_AlwaysClamp);
        SetTooltipEx(lang.audio["audio_volume_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.audio["enable_ngs_support"].c_str(), &config.ngs_enable);
        SetTooltipEx(lang.audio["ngs_description"].c_str());
        ImGui::Spacing();
        ImGui::SliderInt(lang.audio["bgm_volume"].c_str(), &emuenv.cfg.bgm_volume, 0, 100, "%d %%", ImGuiSliderFlags_AlwaysClamp);
        SetTooltipEx(lang.audio["bgm_volume_description"].c_str());
        ImGui::Separator();
        ImGui::Spacing();
        break;
    }

    case SettingsDialogSection::Camera: {
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.camera["front_camera"].c_str());
        // Combo box for camera selection
        static int front_camera = -1;
        auto &cameras = *get_cameras_list(lang);
        if (front_camera == -1) {
            init_default_cameras(emuenv.cfg);
            front_camera = get_camera_combobox_index(emuenv.cfg.front_camera_type, emuenv.cfg.front_camera_id);
        }
        ImGui::Combo("##Front_camera", &front_camera, cameras.data(), cameras.size());
        auto old_front_camera_id = emuenv.cfg.front_camera_id;
        auto old_front_camera_type = emuenv.cfg.front_camera_type;
        auto old_front_camera_color = emuenv.cfg.front_camera_color;
        auto old_front_camera_image = emuenv.cfg.front_camera_image;
        emuenv.cfg.front_camera_type = front_camera;
        if (front_camera >= 2) {
            // Save selected camera name
            emuenv.cfg.front_camera_id = cameras[front_camera];
            emuenv.cfg.front_camera_type = 2;
        } else if (front_camera == 0) {
            // Color input field
            static ImVec4 color = ImGui::ColorConvertU32ToFloat4(emuenv.cfg.front_camera_color);
            ImGui::ColorEdit3("##front_color", (float *)&color);
            emuenv.cfg.front_camera_color = ImGui::ColorConvertFloat4ToU32(color);
        } else if (front_camera == 1) {
            ImGui::Spacing();
            if (emuenv.cfg.front_camera_image.empty()) {
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.camera["image_not_set"].c_str());
            } else {
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", emuenv.cfg.front_camera_image.c_str());
            }
            ImGui::Spacing();
            if (ImGui::Button((lang.camera["set_image"] + "##front_camera").c_str())) {
                fs::path camera_image_path = fs_utils::utf8_to_path(emuenv.cfg.front_camera_image);
                host::dialog::filesystem::Result result = host::dialog::filesystem::open_file(camera_image_path);
                if (result == host::dialog::filesystem::SUCCESS && camera_image_path != fs_utils::utf8_to_path(emuenv.cfg.front_camera_image)) {
                    emuenv.cfg.front_camera_image = fs_utils::path_to_utf8(camera_image_path);
                }
                if (result == host::dialog::filesystem::ERROR) {
                    LOG_CRITICAL("Error initializing file dialog: {}", host::dialog::filesystem::get_error());
                }
            }
        }
        if (old_front_camera_type != emuenv.cfg.front_camera_type || old_front_camera_id != emuenv.cfg.front_camera_id || old_front_camera_color != emuenv.cfg.front_camera_color || old_front_camera_image != emuenv.cfg.front_camera_image) {
            emuenv.camera.front()->update_config(emuenv.cfg.front_camera_type, emuenv.cfg.front_camera_id, emuenv.cfg.front_camera_image, emuenv.cfg.front_camera_color);
        }
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.camera["back_camera"].c_str());
        static int back_camera = -1;
        if (back_camera == -1) {
            back_camera = get_camera_combobox_index(emuenv.cfg.back_camera_type, emuenv.cfg.back_camera_id);
        }
        ImGui::Combo("##Back_camera", &back_camera, cameras.data(), cameras.size());
        auto old_back_camera_id = emuenv.cfg.back_camera_id;
        auto old_back_camera_type = emuenv.cfg.back_camera_type;
        auto old_back_camera_color = emuenv.cfg.back_camera_color;
        auto old_back_camera_image = emuenv.cfg.back_camera_image;
        emuenv.cfg.back_camera_type = back_camera;
        if (back_camera >= 2) {
            // Save selected camera name
            emuenv.cfg.back_camera_id = cameras[back_camera];
            emuenv.cfg.back_camera_type = 2;
        } else if (back_camera == 0) {
            // Color input field
            static ImVec4 color = ImGui::ColorConvertU32ToFloat4(emuenv.cfg.back_camera_color);
            ImGui::ColorEdit3("##back_color", (float *)&color);
            emuenv.cfg.back_camera_color = ImGui::ColorConvertFloat4ToU32(color);
        } else if (back_camera == 1) {
            ImGui::Spacing();
            if (emuenv.cfg.back_camera_image.empty()) {
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.camera["image_not_set"].c_str());
            } else {
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", emuenv.cfg.back_camera_image.c_str());
            }
            ImGui::Spacing();
            if (ImGui::Button((lang.camera["set_image"] + "##back_camera").c_str())) {
                fs::path camera_image_path = fs_utils::utf8_to_path(emuenv.cfg.back_camera_image);
                host::dialog::filesystem::Result result = host::dialog::filesystem::open_file(camera_image_path);
                if (result == host::dialog::filesystem::SUCCESS && camera_image_path != fs_utils::utf8_to_path(emuenv.cfg.back_camera_image)) {
                    emuenv.cfg.back_camera_image = fs_utils::path_to_utf8(camera_image_path);
                }
                if (result == host::dialog::filesystem::ERROR) {
                    LOG_CRITICAL("Error initializing file dialog: {}", host::dialog::filesystem::get_error());
                }
            }
        }
        if (old_back_camera_type != emuenv.cfg.back_camera_type || old_back_camera_id != emuenv.cfg.back_camera_id || old_back_camera_color != emuenv.cfg.back_camera_color || old_back_camera_image != emuenv.cfg.back_camera_image) {
            emuenv.camera.back()->update_config(emuenv.cfg.back_camera_type, emuenv.cfg.back_camera_id, emuenv.cfg.back_camera_image, emuenv.cfg.back_camera_color);
        }
        break;
    }

    case SettingsDialogSection::System: {
        ImGui::Spacing();
        const auto selected_region = std::ranges::find_if(console_region_options, [](const auto &option) {
            return static_cast<int>(option.region) == console_region;
        });
        const std::string region_preview = selected_region == console_region_options.end()
            ? lang.emulator["console_region_invalid"]
            : lang.emulator[selected_region->translation_key];
        ImGui::BeginDisabled(gui.configuration_menu.custom_settings_dialog);
        if (ImGui::BeginCombo(lang.emulator["console_region"].c_str(), region_preview.c_str())) {
            for (const auto &option : console_region_options) {
                const bool is_selected = static_cast<int>(option.region) == console_region;
                const auto &label = lang.emulator[option.translation_key];
                if (ImGui::Selectable(label.c_str(), is_selected))
                    console_region = static_cast<int>(option.region);
                if (is_selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        SetTooltipEx(lang.emulator["console_region_description"].c_str());
        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.system["select_enter_button"].c_str());
        SetTooltipEx(lang.system["enter_button_description"].c_str());
        ImGui::RadioButton(lang.system["circle"].c_str(), &config.sys_button, 0);
        ImGui::RadioButton(lang.system["cross"].c_str(), &config.sys_button, 1);
        ImGui::Spacing();
        ImGui::Checkbox(lang.system["pstv_mode"].c_str(), &config.pstv_mode);
        SetTooltipEx(lang.system["pstv_mode_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.system["show_mode"].c_str(), &emuenv.cfg.show_mode);
        SetTooltipEx(lang.system["show_mode_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.system["demo_mode"].c_str(), &emuenv.cfg.demo_mode);
        SetTooltipEx(lang.system["demo_mode_description"].c_str());

        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT, "%s", "Select Your Preferred Firmware App");
        ImGui::PushItemWidth(ImGui::GetWindowWidth() * 0.5f);
        if (ImGui::BeginListBox("##fw_apps_list", { 0.0f, ImGui::GetTextLineHeightWithSpacing() * 8.25f + ImGui::GetStyle().FramePadding.y * 2.0f })) {
            for (const auto &[path, title] : fw_apps) {
                const auto it = std::find(current_fw_apps.begin(), current_fw_apps.end(), path);
                const bool selected = it != current_fw_apps.end();
                ImGui::PushID(path.c_str());
                if (ImGui::Selectable(title.c_str(), selected)) {
                    if (selected)
                        current_fw_apps.erase(it);
                    else
                        current_fw_apps.push_back(path);
                }
                ImGui::PopID();
                ImGui::ScrollWhenDragging();
            }
            ImGui::EndListBox();
        }
        ImGui::PopItemWidth();

        break;
    }

    case SettingsDialogSection::Shell: {
        ImGui::Spacing();
        ImGui::BeginDisabled(gui.configuration_menu.custom_settings_dialog);
        ImGui::Checkbox("Boot PS Vita OS on startup", &emuenv.cfg.boot_shell_on_startup);
        SetTooltipEx("Start directly in the PS Vita OS shell instead of the application selector.");
        ImGui::Spacing();
        ImGui::Checkbox(gui.lang.app_context.shell["auto_create_appmeta"].c_str(), &emuenv.cfg.auto_create_appmeta);
        ImGui::EndDisabled();
        SetTooltipEx(gui.lang.app_context.shell["auto_create_appmeta_description"].c_str());

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "PSN profile");
        ImGui::TextWrapped("Saved as ur0:user/<active user>/np/myprofile.dat. The country is read from RegMgr; the PSP2 platform tag is written lowercase.");
        ImGui::BeginDisabled(gui.configuration_menu.custom_settings_dialog || !is_valid_profile_user_id(emuenv.io.user_id));
        ImGui::PushItemWidth(400.f * SCALE.x);
        ImGui::InputText("Online ID", reinterpret_cast<char *>(&s_cachedMyProfile.onlineId), sizeof(s_cachedMyProfile.onlineId.data) + sizeof(s_cachedMyProfile.onlineId.term));
        ensure_default_avatar_url();
        ImGui::InputTextWithHint("Avatar URL", "https://...", reinterpret_cast<char *>(&s_cachedMyProfile.avatarUrl), sizeof(s_cachedMyProfile.avatarUrl));
        ImGui::InputTextWithHint("Panel image URL (optional)", "https://...", s_cachedMyProfile.panelUrl, sizeof(s_cachedMyProfile.panelUrl));
        auto panel_color = profile_color_to_imvec4(s_cachedMyProfile.panelBgc);
        if (ImGui::ColorEdit4("Panel color (RGBA)", &panel_color.x))
            s_cachedMyProfile.panelBgc = imvec4_to_profile_color(panel_color);
        ImGui::PopItemWidth();
        if (ImGui::Button("Save PSN profile"))
            save_myprofile(emuenv);
        ImGui::EndDisabled();
        if (!myprofile_status.empty()) {
            const auto status_color = myprofile_status_is_error
                ? ImVec4(1.f, 0.35f, 0.35f, 1.f)
                : GUI_COLOR_TEXT_TITLE;
            ImGui::TextColored(status_color, "%s", myprofile_status.c_str());
        }

        if (!gui.configuration_menu.custom_settings_dialog && !shell_modules.empty()) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang.core["shell_modules_mode"].c_str());
            ImGui::Spacing();
            ImGui::RadioButton(lang.core["shell_automatic"].c_str(), &shell_modules_mode, ModulesMode::AUTOMATIC);
            SetTooltipEx(lang.core["automatic_description"].c_str());
            ImGui::SameLine();
            ImGui::RadioButton(lang.core["shell_auto_manual"].c_str(), &shell_modules_mode, ModulesMode::AUTO_MANUAL);
            SetTooltipEx(lang.core["auto_manual_description"].c_str());
            ImGui::SameLine();
            ImGui::RadioButton(lang.core["shell_manual"].c_str(), &shell_modules_mode, ModulesMode::MANUAL);
            SetTooltipEx(lang.core["manual_description"].c_str());
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang.core["shell_modules_list"].c_str());
            SetTooltipEx(lang.core["shell_select_modules"].c_str());
            ImGui::Spacing();
            ImGui::PushItemWidth(260 * SCALE.x);
            if (ImGui::BeginListBox("##shell_modules_list", { 0.0f, ImGui::GetTextLineHeightWithSpacing() * 8.25f + ImGui::GetStyle().FramePadding.y * 2.0f })) {
                for (auto &m : shell_modules) {
                    const auto module = std::find(shell_lle_modules.begin(), shell_lle_modules.end(), m.first);
                    const bool module_existed = (module != shell_lle_modules.end());
                    if (!gui.module_search_bar.PassFilter(m.first.c_str()))
                        continue;
                    if (ImGui::Selectable(m.first.c_str(), &m.second, shell_modules_mode == ModulesMode::AUTOMATIC ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None)) {
                        if (module_existed)
                            shell_lle_modules.erase(module);
                        else
                            shell_lle_modules.push_back(m.first);
                    }
                    ImGui::ScrollWhenDragging();
                }
                ImGui::EndListBox();
            }
            ImGui::PopItemWidth();
            ImGui::Spacing();
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.core["search_modules"].c_str());
            gui.module_search_bar.Draw("##shell_module_search_bar", 260 * SCALE.x);
            ImGui::Spacing();
            if (ImGui::Button(lang.core["shell_clear_list"].c_str())) {
                shell_lle_modules.clear();
                for (auto &m : shell_modules)
                    m.second = false;
            }
            ImGui::SameLine();
        }
        break;
    }

    case SettingsDialogSection::Emulator: {
        static fs::path identity_import_path;
        static std::string identity_import_result;
        static std::string console_id_reset_result;
        static bool identity_reset = false;
        static bool account_id_reset = false;
        bool show_identity_result = false;
        bool show_console_id_reset_result = false;
        const auto prepare_identity_popup = [&]() {
            const float width = std::min(640.f * SCALE.x, VIEWPORT_SIZE.x * 0.9f);
            ImGui::SetNextWindowPos(ImVec2(VIEWPORT_POS.x + VIEWPORT_SIZE.x / 2.f, VIEWPORT_POS.y + VIEWPORT_SIZE.y / 2.f),
                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(width, 0.f), ImGuiCond_Always);
            ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.f), ImVec2(width, VIEWPORT_SIZE.y * 0.9f));
        };
        const auto draw_identity_popup_title = [&]() {
            const auto &title = lang.emulator[account_id_reset ? "reset_account_id" : identity_reset ? "reset_savedata_identity"
                                                                                                     : "import_savedata_identity"];
            const float available = ImGui::GetContentRegionAvail().x;
            const float title_width = ImGui::CalcTextSize(title.c_str()).x;
            if (title_width < available)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - title_width) / 2.f);
            ImGui::PushTextWrapPos(0.f);
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", title.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
        };
        ImGui::Spacing();
        const auto identity_buttons_start = ImGui::GetCursorPosX();
        const auto identity_buttons_width = ImGui::GetContentRegionAvail().x;
        if (ImGui::Button(lang.emulator["import_savedata_identity"].c_str())) {
            identity_reset = false;
            account_id_reset = false;
            if (!emuenv.io.app_path.empty()) {
                identity_import_result = lang.emulator["import_savedata_identity_running"];
                ImGui::OpenPopup("##identity_import_result");
            } else {
                const auto result = host::dialog::filesystem::open_file(identity_import_path, { { "Savedata SFO", { "sfo" } } });
                if (result == host::dialog::filesystem::Result::SUCCESS)
                    ImGui::OpenPopup("##identity_import_confirm");
                else if (result == host::dialog::filesystem::Result::ERROR) {
                    identity_import_result = host::dialog::filesystem::get_error();
                    LOG_ERROR("Cannot select savedata SFO: {}", identity_import_result);
                    ImGui::OpenPopup("##identity_import_result");
                }
            }
        }
        const auto reset_button_width = ImGui::CalcTextSize(lang.emulator["reset_savedata_identity"].c_str()).x + ImGui::GetStyle().FramePadding.x * 2.f;
        if (ImGui::GetCursorPosX() - identity_buttons_start + ImGui::GetItemRectSize().x + ImGui::GetStyle().ItemSpacing.x + reset_button_width <= identity_buttons_width)
            ImGui::SameLine();
        if (ImGui::Button(lang.emulator["reset_savedata_identity"].c_str())) {
            identity_reset = true;
            account_id_reset = false;
            if (!emuenv.io.app_path.empty()) {
                identity_import_result = lang.emulator["identity_change_running"];
                ImGui::OpenPopup("##identity_import_result");
            } else {
                ImGui::OpenPopup("##identity_import_confirm");
            }
        }
        ImGui::Spacing();
        if (ImGui::Button(lang.emulator["reset_account_id"].c_str())) {
            identity_reset = false;
            account_id_reset = true;
            if (!emuenv.io.app_path.empty()) {
                identity_import_result = lang.emulator["identity_change_running"];
                ImGui::OpenPopup("##identity_import_result");
            } else {
                ImGui::OpenPopup("##identity_import_confirm");
            }
        }
        ImGui::Spacing();
        if (ImGui::Button(lang.emulator["reset_console_id"].c_str())) {
            if (!emuenv.io.app_path.empty()) {
                console_id_reset_result = lang.emulator["console_id_change_running"];
                ImGui::OpenPopup("##console_id_reset_result");
            } else {
                ImGui::OpenPopup("##console_id_reset_confirm");
            }
        }
        prepare_identity_popup();
        constexpr auto identity_popup_flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::BeginPopupModal("##identity_import_confirm", nullptr, identity_popup_flags)) {
            draw_identity_popup_title();
            const auto &confirm_text = lang.emulator[account_id_reset ? "reset_account_id_confirm" : identity_reset ? "reset_savedata_identity_confirm"
                                                                                                                    : "import_savedata_identity_confirm"];
            ImGui::TextWrapped("%s", confirm_text.c_str());
            ImGui::Spacing();
            const auto &style = ImGui::GetStyle();
            const auto &import_label = lang.emulator[account_id_reset ? "reset_account_id_action" : identity_reset ? "reset_savedata_identity_action"
                                                                                                                   : "import_savedata_identity_action"];
            const auto &cancel_label = lang.emulator["import_savedata_identity_cancel"];
            const float import_width = std::max(100.f * SCALE.x, ImGui::CalcTextSize(import_label.c_str()).x + style.FramePadding.x * 2.f);
            const float cancel_width = std::max(100.f * SCALE.x, ImGui::CalcTextSize(cancel_label.c_str()).x + style.FramePadding.x * 2.f);
            const float available = ImGui::GetContentRegionAvail().x;
            const bool same_line = import_width + style.ItemSpacing.x + cancel_width <= available;
            const float buttons_width = same_line ? import_width + style.ItemSpacing.x + cancel_width : import_width;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (available - buttons_width) / 2.f));
            if (ImGui::Button(import_label.c_str(), ImVec2(std::min(import_width, available), 0.f))) {
                try {
                    if (!emuenv.io.app_path.empty()) {
                        identity_import_result = lang.emulator["identity_change_running"];
                    } else if (account_id_reset) {
                        if (app::reset_account_id(emuenv.regmgr))
                            identity_import_result = lang.emulator["reset_account_id_success"];
                        else
                            identity_import_result = lang.emulator["identity_change_failed"];
                    } else if (identity_reset) {
                        if (app::reset_savedata_open_psid(emuenv.vita_fs_path))
                            identity_import_result = lang.emulator["reset_savedata_identity_success"];
                        else
                            identity_import_result = lang.emulator["identity_change_failed"];
                    } else {
                        std::string identity_error;
                        const auto identity = sfo::read_savedata_identity(identity_import_path, identity_error);
                        if (identity) {
                            if (app::import_savedata_identity(emuenv.vita_fs_path, emuenv.regmgr, *identity))
                                identity_import_result = lang.emulator["import_savedata_identity_success"];
                            else
                                identity_import_result = lang.emulator["identity_change_failed"];
                        } else {
                            identity_import_result = identity_error;
                        }
                    }
                } catch (const std::runtime_error &error) {
                    LOG_ERROR("Cannot change savedata identity: {}", error.what());
                    identity_import_result = lang.emulator["identity_change_failed"];
                } catch (const std::bad_alloc &) {
                    identity_import_result = lang.emulator["identity_change_memory"];
                    LOG_ERROR("{}", identity_import_result);
                }
                ImGui::CloseCurrentPopup();
                show_identity_result = true;
            }
            if (same_line)
                ImGui::SameLine();
            else
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (available - cancel_width) / 2.f));
            if (ImGui::Button(cancel_label.c_str(), ImVec2(std::min(cancel_width, available), 0.f)))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        if (show_identity_result)
            ImGui::OpenPopup("##identity_import_result");
        prepare_identity_popup();
        if (ImGui::BeginPopupModal("##identity_import_result", nullptr, identity_popup_flags)) {
            draw_identity_popup_title();
            ImGui::TextWrapped("%s", identity_import_result.c_str());
            ImGui::Spacing();
            const float available = ImGui::GetContentRegionAvail().x;
            const float button_width = std::min(available, std::max(100.f * SCALE.x, ImGui::CalcTextSize(common["close"].c_str()).x + ImGui::GetStyle().FramePadding.x * 2.f));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - button_width) / 2.f);
            if (ImGui::Button(common["close"].c_str(), ImVec2(button_width, 0.f)))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        prepare_identity_popup();
        if (ImGui::BeginPopupModal("##console_id_reset_confirm", nullptr, identity_popup_flags)) {
            const auto &title = lang.emulator["reset_console_id"];
            const float available = ImGui::GetContentRegionAvail().x;
            const float title_width = ImGui::CalcTextSize(title.c_str()).x;
            if (title_width < available)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - title_width) / 2.f);
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", title.c_str());
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::TextWrapped("%s", lang.emulator["console_id_reset_confirm"].c_str());
            ImGui::Spacing();
            const auto &style = ImGui::GetStyle();
            const auto &action_label = lang.emulator["console_id_reset_action"];
            const auto &cancel_label = lang.emulator["import_savedata_identity_cancel"];
            const float action_width = std::max(100.f * SCALE.x, ImGui::CalcTextSize(action_label.c_str()).x + style.FramePadding.x * 2.f);
            const float cancel_width = std::max(100.f * SCALE.x, ImGui::CalcTextSize(cancel_label.c_str()).x + style.FramePadding.x * 2.f);
            const float available_width = ImGui::GetContentRegionAvail().x;
            const bool same_line = action_width + style.ItemSpacing.x + cancel_width <= available_width;
            const float buttons_width = same_line ? action_width + style.ItemSpacing.x + cancel_width : action_width;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (available_width - buttons_width) / 2.f));
            if (ImGui::Button(action_label.c_str(), ImVec2(std::min(action_width, available_width), 0.f))) {
                try {
                    if (!emuenv.io.app_path.empty()) {
                        console_id_reset_result = lang.emulator["console_id_change_running"];
                    } else if (app::reset_console_id(emuenv.vita_fs_path, console_region_product_code(console_region),
                                   emuenv.cfg.pstv_mode ? 0x0201 : 0x0014)) {
                        console_id_reset_result = lang.emulator["console_id_reset_success"];
                    } else {
                        console_id_reset_result = lang.emulator["identity_change_failed"];
                    }
                } catch (const std::bad_alloc &) {
                    console_id_reset_result = lang.emulator["console_id_reset_memory"];
                    LOG_ERROR("{}", console_id_reset_result);
                }
                ImGui::CloseCurrentPopup();
                show_console_id_reset_result = true;
            }
            if (same_line)
                ImGui::SameLine();
            else
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (available_width - cancel_width) / 2.f));
            if (ImGui::Button(cancel_label.c_str(), ImVec2(std::min(cancel_width, available_width), 0.f)))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        if (show_console_id_reset_result)
            ImGui::OpenPopup("##console_id_reset_result");
        prepare_identity_popup();
        if (ImGui::BeginPopupModal("##console_id_reset_result", nullptr, identity_popup_flags)) {
            const auto &title = lang.emulator["reset_console_id"];
            const float available = ImGui::GetContentRegionAvail().x;
            const float title_width = ImGui::CalcTextSize(title.c_str()).x;
            if (title_width < available)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - title_width) / 2.f);
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", title.c_str());
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::TextWrapped("%s", console_id_reset_result.c_str());
            ImGui::Spacing();
            const float available_width = ImGui::GetContentRegionAvail().x;
            const float button_width = std::min(available_width, std::max(100.f * SCALE.x, ImGui::CalcTextSize(common["close"].c_str()).x + ImGui::GetStyle().FramePadding.x * 2.f));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available_width - button_width) / 2.f);
            if (ImGui::Button(common["close"].c_str(), ImVec2(button_width, 0.f)))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
#ifndef __ANDROID__
        ImGui::Spacing();
        ImGui::Checkbox(lang.emulator["boot_apps_full_screen"].c_str(), &emuenv.cfg.boot_apps_full_screen);
#endif
        ImGui::Spacing();

        const char *LIST_LOG_LEVEL[] = { lang.emulator["trace"].c_str(), gui.lang.main_menubar.debug["title"].c_str(), lang.emulator["info"].c_str(), lang.emulator["warning"].c_str(), lang.emulator["error"].c_str(), lang.emulator["critical"].c_str(), lang.emulator["off"].c_str() };
        if (ImGui::Combo(lang.emulator["log_level"].c_str(), &emuenv.cfg.log_level, LIST_LOG_LEVEL, IM_ARRAYSIZE(LIST_LOG_LEVEL)))
            logging::set_level(static_cast<spdlog::level::level_enum>(emuenv.cfg.log_level));
        SetTooltipEx(lang.emulator["select_log_level"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.emulator["archive_log"].c_str(), &emuenv.cfg.archive_log);
        SetTooltipEx(lang.emulator["archive_log_description"].c_str());
        ImGui::SameLine();
#ifdef USE_DISCORD
        ImGui::Checkbox("Discord Rich Presence", &emuenv.cfg.discord_rich_presence);
        SetTooltipEx(lang.emulator["discord_rich_presence"].c_str());
#endif
        ImGui::Checkbox(lang.emulator["texture_cache"].c_str(), &config.texture_cache);
        SetTooltipEx(lang.emulator["texture_cache_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.emulator["show_compile_shaders"].c_str(), &emuenv.cfg.show_compile_shaders);
        SetTooltipEx(lang.emulator["compile_shaders_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.emulator["show_touchpad_cursor"].c_str(), &config.show_touchpad_cursor);
        SetTooltipEx(lang.emulator["touchpad_cursor_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.emulator["log_compat_warn"].c_str(), &emuenv.cfg.log_compat_warn);
        SetTooltipEx(lang.emulator["log_compat_warn_description"].c_str());
        ImGui::Spacing();
        const char *LIST_UPDATE_MODES[] = {
            lang.emulator["update_mode_off"].c_str(),
            lang.emulator["update_mode_prompt"].c_str(),
            lang.emulator["update_mode_background"].c_str(),
            lang.emulator["update_mode_auto"].c_str()
        };
        int update_check_mode = emuenv.cfg.check_for_updates_mode;
        if (update_check_mode < static_cast<int>(UPDATE_STARTUP_OFF) || update_check_mode > static_cast<int>(UPDATE_STARTUP_AUTO))
            update_check_mode = static_cast<int>(UPDATE_STARTUP_PROMPT);
        if (ImGui::Combo(lang.emulator["check_for_updates"].c_str(), &update_check_mode, LIST_UPDATE_MODES, IM_ARRAYSIZE(LIST_UPDATE_MODES))) {
            emuenv.cfg.check_for_updates_mode = update_check_mode;
            emuenv.cfg.check_for_updates = update_check_mode != static_cast<int>(UPDATE_STARTUP_OFF);
        }
        SetTooltipEx(lang.emulator["check_for_updates_description"].c_str());

        ImGui::Spacing();
        ImGui::SliderInt(lang.emulator["file_loading_delay"].c_str(), &config.file_loading_delay, 0, 30, "%d ms", ImGuiSliderFlags_AlwaysClamp);
        SetTooltipEx(lang.emulator["file_loading_delay_description"].c_str());
        ImGui::Separator();
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.emulator["performance_overlay"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.emulator["performance_overlay"].c_str(), &emuenv.cfg.performance_overlay);
        SetTooltipEx(lang.emulator["performance_overlay_description"].c_str());
        if (emuenv.cfg.performance_overlay) {
            const char *LIST_OVERLAY_DETAIL[] = { lang.emulator["minimum"].c_str(), lang.emulator["low"].c_str(), lang.emulator["medium"].c_str(), lang.emulator["maximum"].c_str() };
            ImGui::Combo(lang.emulator["detail"].c_str(), &emuenv.cfg.performance_overlay_detail, LIST_OVERLAY_DETAIL, IM_ARRAYSIZE(LIST_OVERLAY_DETAIL));
            SetTooltipEx(lang.emulator["select_detail"].c_str());
            const char *LIST_OVERLAY_POSITION[] = { lang.emulator["top_left"].c_str(), lang.emulator["top_center"].c_str(), lang.emulator["top_right"].c_str(), lang.emulator["bottom_left"].c_str(), lang.emulator["bottom_center"].c_str(), lang.emulator["bottom_right"].c_str() };
            ImGui::Combo(lang.emulator["position"].c_str(), &emuenv.cfg.performance_overlay_position, LIST_OVERLAY_POSITION, IM_ARRAYSIZE(LIST_OVERLAY_POSITION));
            SetTooltipEx(lang.emulator["select_position"].c_str());
        }
        ImGui::Spacing();
#ifndef _WIN32
        ImGui::Checkbox(lang.emulator["case_insensitive"].c_str(), &emuenv.io.case_isens_find_enabled);
        SetTooltipEx(lang.emulator["case_insensitive_description"].c_str());
#endif
        ImGui::Separator();
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.emulator["emu_storage_folder"].c_str());
        ImGui::Spacing();
        ImGui::PushItemWidth(320);
        ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", lang.emulator["current_emu_path"].c_str(), emuenv.vita_fs_path.c_str());
        ImGui::PopItemWidth();
        ImGui::Spacing();
        if (ImGui::Button(lang.emulator["change_emu_path"].c_str()))
            change_emulator_path(gui, emuenv);
        SetTooltipEx(lang.emulator["change_emu_path_description"].c_str());
        if (emuenv.vita_fs_path != emuenv.default_path) {
            ImGui::SameLine();
            if (ImGui::Button(lang.emulator["reset_emu_path"].c_str())) {
                if (emuenv.default_path != emuenv.vita_fs_path) {
                    gui.theme_preview_loader.reset();
                    gui.theme_catalog_loader.reset();
                    app::switch_emulator_path(emuenv, emuenv.default_path);

                    // Refresh the working paths
                    reset_emulator(gui, emuenv);
                    LOG_INFO("Successfully restored default path for Vita3K files to: {}", emuenv.vita_fs_path);
                }
            }
            SetTooltipEx(lang.emulator["reset_emu_path_description"].c_str());
        }
        ImGui::Spacing();
        ImGui::Separator();
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.emulator["custom_config_settings"].c_str());
        ImGui::Spacing();
        if (ImGui::Button(lang.emulator["clear_custom_config"].c_str())) {
            if (fs::remove_all(emuenv.config_path / "config")) {
                LOG_INFO("Clear all custom config settings successfully.");
            }
        }
        ImGui::Spacing();
        ImGui::Separator();
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang.emulator["screenshot_image_type"].c_str());
        ImGui::Spacing();
        const char *LIST_IMG_FORMAT[] = { lang.emulator["null"].c_str(), "JPEG", "PNG" };
        ImGui::Combo(lang.emulator["screenshot_format"].c_str(), &emuenv.cfg.screenshot_format, LIST_IMG_FORMAT, IM_ARRAYSIZE(LIST_IMG_FORMAT));
        break;
    }

    case SettingsDialogSection::Gui: {
        ImGui::Spacing();
        ImGui::Checkbox(lang.gui["show_gui"].c_str(), &emuenv.cfg.show_gui);
        SetTooltipEx(lang.gui["gui_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.gui["show_info_bar"].c_str(), &emuenv.cfg.show_info_bar);
        SetTooltipEx(lang.gui["info_bar_description"].c_str());
#if defined(HAS_QT) || defined(__ANDROID__)
        if (!is_custom_config) {
            ImGui::Spacing();
#ifdef __ANDROID__
            const char *LIST_GUI_BACKEND[] = { "ImGui", "Compose" };
            int gui_backend = emuenv.cfg.gui_backend == "Compose" ? 1 : 0;
#else
            const char *LIST_GUI_BACKEND[] = { "ImGui", "Qt" };
            int gui_backend = emuenv.cfg.gui_backend == "Qt" ? 1 : 0;
#endif
            if (ImGui::Combo(lang.gui["gui_backend"].c_str(), &gui_backend, LIST_GUI_BACKEND, IM_ARRAYSIZE(LIST_GUI_BACKEND)))
                emuenv.cfg.gui_backend = LIST_GUI_BACKEND[gui_backend];
            SetTooltipEx(lang.gui["gui_backend_description"].c_str());
        }
#endif
        ImGui::Spacing();
        const std::string system_lang_name = fmt::format("{}: {}", lang.system["title"], get_sys_lang_name(config.sys_lang));
        std::vector<const char *> list_user_lang_str{ system_lang_name.c_str() };
        static std::map<std::string, std::string> static_list_user_lang_names = {
            { "id", "Indonesia" },
            { "ms", "Malaysia" },
            { "ua", reinterpret_cast<const char *>(u8"Українська") },
        };
        for (const auto &l : list_user_lang)
            list_user_lang_str.push_back(static_list_user_lang_names.contains(l) ? static_list_user_lang_names[l].c_str() : l.c_str());
        if (ImGui::Combo(lang.gui["user_lang"].c_str(), &current_user_lang, list_user_lang_str.data(), static_cast<int>(list_user_lang_str.size()), 4)) {
            if (current_user_lang != 0)
                emuenv.cfg.user_lang = list_user_lang[current_user_lang - 1];
            else
                emuenv.cfg.user_lang.clear();

            gui::init_lang(gui.lang, emuenv);
        }
        SetTooltipEx(lang.gui["select_user_lang"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.gui["display_info_message"].c_str(), &emuenv.cfg.display_info_message);
        SetTooltipEx(lang.gui["display_info_message_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.gui["display_system_apps"].c_str(), &emuenv.cfg.display_system_apps);
        SetTooltipEx(lang.gui["display_system_apps_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.gui["show_live_area_screen"].c_str(), &emuenv.cfg.show_live_area_screen);
        SetTooltipEx(lang.gui["live_area_screen_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.gui["stretch_the_display_area"].c_str(), &config.stretch_the_display_area);
        SetTooltipEx(lang.gui["stretch_the_display_area_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.gui["apps_list_grid"].c_str(), &emuenv.cfg.apps_list_grid);
        SetTooltipEx(lang.gui["apps_list_grid_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.gui["fullscreen_hd_res_pixel_perfect"].c_str(), &config.fullscreen_hd_res_pixel_perfect);
        SetTooltipEx(lang.gui["fullscreen_hd_res_pixel_perfect_description"].c_str());
        if (!emuenv.cfg.apps_list_grid) {
            ImGui::Spacing();
            ImGui::SliderInt(lang.gui["icon_size"].c_str(), &emuenv.cfg.icon_size, 64, 128);
            SetTooltipEx(lang.gui["select_icon_size"].c_str());
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, lang.gui["font_support"].c_str());
        ImGui::Spacing();
        if (gui.fw_font) {
            ImGui::Checkbox(lang.gui["asia_font_support"].c_str(), &emuenv.cfg.asia_font_support);
            SetTooltipEx(lang.gui["asia_font_support_description"].c_str());
        } else {
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", firmware_font["no_font_exist"].c_str());
            if (ImGui::Button(gui.lang.welcome["download_sys_firmware"].c_str()))
                open_path("https://bit.ly/2P2rb0r");
            SetTooltipEx(lang.gui["firmware_font_package_description"].c_str());
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, lang.gui["theme_background"].c_str());
        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", lang.gui["current_theme_content_id"].c_str(), user.theme_id.c_str());
        if (user.theme_id != "default") {
            ImGui::Spacing();
            if (ImGui::Button(lang.gui["reset_default_theme"].c_str()) && apply_theme(gui, emuenv, "default")) {
                user.theme_id = "default";
                user.use_theme_bg = !gui.theme_backgrounds.empty();
                user.start_path.clear();
                user.start_type = "default";
                app::save_user(emuenv, emuenv.io.user_id);
                init_theme_start_background(gui, emuenv, "default");
                init_apps_icon(gui, emuenv, gui.app_selector.emu_apps);
            }
            ImGui::SameLine();
        }
        if (!gui.theme_backgrounds.empty())
            if (ImGui::Checkbox(lang.gui["using_theme_background"].c_str(), &user.use_theme_bg))
                app::save_user(emuenv, emuenv.io.user_id);

        if (!gui.user_backgrounds.empty()) {
            ImGui::Spacing();
            if (ImGui::Button(lang.gui["clean_user_backgrounds"].c_str())) {
                gui.user_backgrounds[user.backgrounds[gui.current_user_bg]] = {};
                gui.user_backgrounds.clear();
                if (!gui.theme_backgrounds.empty())
                    user.use_theme_bg = true;
                user.backgrounds.clear();
                app::save_user(emuenv, emuenv.io.user_id);
            }
        }
        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", lang.gui["current_start_background"].c_str(), user.start_type.c_str());
        if (((user.theme_id == "default") && (user.start_type != "default")) || ((user.theme_id != "default") && (user.start_type != "theme"))) {
            ImGui::Spacing();
            if (ImGui::Button(lang.gui["reset_start_background"].c_str())) {
                user.start_path.clear();
                init_theme_start_background(gui, emuenv, user.theme_id);
                user.start_type = (user.theme_id == "default") ? "default" : "theme";
                app::save_user(emuenv, emuenv.io.user_id);
            }
        }
        if (!gui.theme_backgrounds.empty() || !gui.user_backgrounds.empty()) {
            ImGui::Spacing();
            ImGui::SliderFloat(lang.gui["background_alpha"].c_str(), &emuenv.cfg.background_alpha, 0.999f, 0.000f);
            SetTooltipEx(lang.gui["select_background_alpha"].c_str());
        }
        if (!gui.theme_backgrounds.empty() || (gui.user_backgrounds.size() > 1)) {
            ImGui::Spacing();
            ImGui::SliderInt(lang.gui["delay_background"].c_str(), &emuenv.cfg.delay_background, 4, 60);
            SetTooltipEx(lang.gui["select_delay_background"].c_str());
        }
        ImGui::Spacing();
        ImGui::SliderInt(lang.gui["delay_start"].c_str(), &emuenv.cfg.delay_start, 30, 300);
        SetTooltipEx(lang.gui["select_delay_start"].c_str());
        break;
    }

    case SettingsDialogSection::Network: {
        ImGui::Spacing();

        // PSN
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, "PlayStation Network");
        ImGui::Spacing();
        ImGui::Checkbox(lang.network["psn_signed_in"].c_str(), &config.psn_signed_in);
        SetTooltipEx(lang.network["psn_signed_in_description"].c_str());

        const auto addrs = net_utils::get_all_assigned_addrs();
        const auto ethernet_interfaces = net_utils::get_assigned_addrs_by_type(addrs, net_utils::InterfaceType::Ethernet);
        const auto wifi_interfaces = net_utils::get_assigned_addrs_by_type(addrs, net_utils::InterfaceType::Wifi);
        const auto draw_interface_combo = [](const char *label,
                                              const char *none_text,
                                              const char *unavailable_text,
                                              const std::vector<net_utils::AssignedAddr> &interfaces,
                                              int &selected_index) {
            const float combo_width = std::max(1.0f,
                ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(label).x - ImGui::GetStyle().ItemSpacing.x);
            ImGui::PushItemWidth(combo_width);
            if (selected_index < net_utils::NO_NETWORK_INTERFACE)
                selected_index = net_utils::NO_NETWORK_INTERFACE;
            std::vector<std::string> labels;
            std::vector<const char *> items;
            labels.reserve(interfaces.size());
            items.reserve(interfaces.size() + 2);
            items.push_back(none_text);
            for (const auto &interface : interfaces) {
                const bool duplicate_name = std::count_if(interfaces.begin(), interfaces.end(), [&](const auto &entry) {
                    return entry.name == interface.name;
                }) > 1;
                if (duplicate_name)
                    labels.push_back(fmt::format("{} ({}) [{}]", interface.addr, interface.name,
                        interface.adapter_id.empty() ? std::to_string(interface.interface_index) : interface.adapter_id));
                else
                    labels.push_back(fmt::format("{} ({})", interface.addr, interface.name));
                items.push_back(labels.back().c_str());
            }
            int combo_index = selected_index == net_utils::NO_NETWORK_INTERFACE ? 0 : selected_index + 1;
            if (selected_index >= static_cast<int>(interfaces.size())) {
                labels.push_back(fmt::format("{} ({})", unavailable_text, selected_index));
                items.push_back(labels.back().c_str());
                combo_index = static_cast<int>(items.size()) - 1;
            }
            if (ImGui::Combo(label, &combo_index, items.data(), static_cast<int>(items.size())))
                selected_index = combo_index - 1;
            ImGui::PopItemWidth();
        };

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, lang.network["host_interfaces"].c_str());
        if (config.pstv_mode) {
            draw_interface_combo(lang.network["ethernet"].c_str(),
                lang.network["none"].c_str(), lang.network["unavailable_interface"].c_str(), ethernet_interfaces, ethernet_addr);
            SetTooltipEx(lang.network["interface_selection_description"].c_str());
            draw_interface_combo(lang.network["wifi"].c_str(),
                lang.network["none"].c_str(), lang.network["unavailable_interface"].c_str(), wifi_interfaces, wifi_addr);
        } else {
            std::vector<std::string> labels;
            if (dolce_addr < net_utils::NO_NETWORK_INTERFACE)
                dolce_addr = net_utils::NO_NETWORK_INTERFACE;
            std::vector<const char *> items{ lang.network["none"].c_str() };
            std::vector<int> indices{ net_utils::NO_NETWORK_INTERFACE };
            labels.reserve(addrs.size() + 1);
            items.reserve(addrs.size() + 3);
            indices.reserve(addrs.size() + 3);
            for (size_t i = 0; i < addrs.size(); ++i) {
                const auto &addr = addrs[i];
                if (addr.name == "localhost" && addr.addr == "127.0.0.1")
                    continue;
                labels.push_back(fmt::format("{} ({})", addr.addr, addr.name));
                items.push_back(labels.back().c_str());
                indices.push_back(static_cast<int>(i));
            }
            auto selected = std::find(indices.begin(), indices.end(), dolce_addr);
            if (selected == indices.end() && dolce_addr >= 0) {
                LOG_WARN("Invalid adhoc address index {}, selecting the first address", adhoc_addr);
                dolce_addr = 0;
            }
            int combo_index = selected == indices.end() ? 0 : static_cast<int>(selected - indices.begin());
            if (ImGui::Combo(lang.network["host_interface"].c_str(), &combo_index, items.data(), static_cast<int>(items.size())))
                dolce_addr = indices[combo_index];
        }
        SetTooltipEx(lang.network["interface_selection_description"].c_str());

        // Adhoc
        ImGui::BeginDisabled(is_custom_config);
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, "Adhoc");
        ImGui::Spacing();

        std::vector<std::string> addrsStrings;
        std::vector<const char *> addrsSelect;
        std::vector<const char *> nMaskSelect;
        addrsStrings.reserve(addrs.size());
        addrsSelect.reserve(addrs.size());
        nMaskSelect.reserve(addrs.size());

        for (const auto &addr : addrs) {
            addrsStrings.emplace_back(fmt::format("{} ({})", addr.addr, addr.name));
            addrsSelect.emplace_back(addrsStrings.back().c_str());
            nMaskSelect.emplace_back(addr.netMask.c_str());
        }

        if (!addrs.empty()) {
            if (adhoc_addr < 0 || static_cast<size_t>(adhoc_addr) >= addrs.size()) {
                LOG_WARN("Invalid adhoc address index {}, selecting the first address", adhoc_addr);
                adhoc_addr = 0;
            }
            ImGui::PushItemWidth(ImGui::CalcTextSize(addrsStrings[adhoc_addr].c_str()).x + (30.f * SCALE.x));
            ImGui::Combo(lang.network["ip_address"].c_str(), &adhoc_addr, addrsSelect.data(), static_cast<int>(addrsSelect.size()));
            SetTooltipEx(lang.network["ip_address_description"].c_str());

            ImGui::BeginDisabled();
            ImGui::Combo(lang.network["subnet_mask"].c_str(), &adhoc_addr, nMaskSelect.data(), static_cast<int>(nMaskSelect.size()));
            ImGui::EndDisabled();
            ImGui::PopItemWidth();
        }
        ImGui::EndDisabled();

        // HTTP
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        TextColoredCentered(GUI_COLOR_TEXT_MENUBAR, "HTTP");
        ImGui::Spacing();
        ImGui::Checkbox(lang.network["enable_http"].c_str(), &emuenv.cfg.http_enable);
        SetTooltipEx(lang.network["enable_http_description"].c_str());
        ImGui::Spacing();
        ImGui::SliderInt(lang.network["timeout_attempts"].c_str(), &emuenv.cfg.http_timeout_attempts, 0, 100);
        SetTooltipEx(lang.network["timeout_attempts_description"].c_str());
        ImGui::SliderInt(lang.network["timeout_sleep"].c_str(), &emuenv.cfg.http_timeout_sleep_ms, 50, 3000);
        SetTooltipEx(lang.network["timeout_sleep_description"].c_str());
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::SliderInt(lang.network["read_end_attempts"].c_str(), &emuenv.cfg.http_read_end_attempts, 0, 100);
        SetTooltipEx(lang.network["read_end_attempts_description"].c_str());
        ImGui::SliderInt(lang.network["read_end_sleep"].c_str(), &emuenv.cfg.http_read_end_sleep_ms, 50, 3000);
        SetTooltipEx(lang.network["read_end_sleep_description"].c_str());
        break;
    }

    case SettingsDialogSection::Debug: {
        ImGui::Spacing();
        ImGui::Checkbox(lang.debug["log_imports"].c_str(), &emuenv.kernel.debugger.log_imports);
        ImGui::SameLine();
        SetTooltipEx(lang.debug["log_imports_description"].c_str());
        ImGui::Checkbox(lang.debug["log_exports"].c_str(), &emuenv.kernel.debugger.log_exports);
        SetTooltipEx(lang.debug["log_exports_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.debug["log_active_shaders"].c_str(), &config.log_active_shaders);
        SetTooltipEx(lang.debug["log_active_shaders_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang.debug["log_uniforms"].c_str(), &config.log_uniforms);
        ImGui::SameLine();
        SetTooltipEx(lang.debug["log_uniforms_description"].c_str());
        ImGui::Checkbox(lang.debug["color_surface_debug"].c_str(), &config.color_surface_debug);
        SetTooltipEx(lang.debug["color_surface_debug_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang.debug["dump_elfs"].c_str(), &emuenv.kernel.debugger.dump_elfs);
        SetTooltipEx(lang.debug["dump_elfs_description"].c_str());
        if (emuenv.backend_renderer == renderer::Backend::Vulkan) {
            ImGui::Spacing();
            ImGui::Checkbox(lang.debug["validation_layer"].c_str(), &config.validation_layer);
            ImGui::SameLine();
            SetTooltipEx(lang.debug["validation_layer_description"].c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button(emuenv.kernel.debugger.watch_code ? lang.debug["unwatch_code"].c_str() : lang.debug["watch_code"].c_str())) {
            emuenv.kernel.debugger.watch_code = !emuenv.kernel.debugger.watch_code;
            emuenv.kernel.debugger.update_watches();
        }
        ImGui::SameLine();
        if (ImGui::Button(emuenv.kernel.debugger.watch_memory ? lang.debug["unwatch_memory"].c_str() : lang.debug["watch_memory"].c_str())) {
            emuenv.kernel.debugger.watch_memory = !emuenv.kernel.debugger.watch_memory;
            emuenv.kernel.debugger.update_watches();
        }
        ImGui::SameLine();
        if (ImGui::Button(emuenv.kernel.debugger.watch_import_calls ? lang.debug["unwatch_import_calls"].c_str() : lang.debug["watch_import_calls"].c_str())) {
            emuenv.kernel.debugger.watch_import_calls = !emuenv.kernel.debugger.watch_import_calls;
            emuenv.kernel.debugger.update_watches();
        }

#ifdef TRACY_ENABLE
        // Tracy profiler settings
        ImGui::Spacing();
        ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "Tracy Profiler");

        ImGui::Text("The Tracy profiler implementation in the emulator allows among other\n"
                    "things to track the functions that a game calls in real-time\n"
                    "and visualize them in a timeline with timings for every frame and audio buffer.");

        // Primitive Tracy implementation
        ImGui::Checkbox("Primitive implementation", &config.tracy_primitive_impl);
        SetTooltipEx("The primitive Tracy implementation for HLE modules allows for\n"
                     "all HLE module calls to be logged without manual instrumentation needed.\n"
                     "However it is just a general workaround that doesn't count for statistic\n"
                     "analysis neither for trace searching on Tracy.\n\n"
                     "Due to the amount of functions being logged due to this implementation\n"
                     "Tracy logs can become gigabytes long in a matter of minutes. Because of this\n"
                     "it is only recommended to be used when the module(s) to debug aren't available for\n"
                     "advanced profiling or a more general overview of the function calls is needed and\n"
                     "in a PC with at least 12GB (Linux) or 16GB (Windows) of RAM.");

        // ImGui::Text("The Tracy profiler is not available in Release builds, please compile Vita3K\nfrom source using"
        // " either the RelWithDebInfo or Debug builds in order to use it.");

        // Text to display along the modules list
        const char *tracy_modules_list_label = "Available modules for advanced profiling\n\n"
                                               "Modules enabled for advanced profiling don't\n"
                                               "only provide function call timings but\n"
                                               "also log the arguments they were called\n"
                                               "with for every single function call\n"
                                               "except arguments driving a large amount\n"
                                               "of data such as large sized arrays.\n\n"
                                               "Advanced profiling requires functions to\n"
                                               "be manually instrumented in source code.";

        // Tracy modules list
        static std::vector<std::string> tracy_modules = tracy_module_utils::get_available_module_names();
        if (ImGui::BeginListBox(tracy_modules_list_label, { CONTENT_SIZE.x / 2.f, ImGui::GetTextLineHeightWithSpacing() * 8.25f + ImGui::GetStyle().FramePadding.y * 2.0f })) {
            // Get all HLE modules available for advanced profiling using Tracy. Do it only once.
            // For every HLE module available for advanced profiling using Tracy
            for (auto &module : tracy_modules) {
                const bool activation_state = vector_utils::contains(config.tracy_advanced_profiling_modules, module);
                // Create selectable item using module name and get activation state
                if (ImGui::Selectable(module.c_str(), activation_state)) {
                    // Change activation state if module is clicked/selected
                    if (activation_state)
                        std::erase(config.tracy_advanced_profiling_modules, module);
                    else
                        config.tracy_advanced_profiling_modules.push_back(module);
                }
            }
            ImGui::ScrollWhenDragging();
            ImGui::EndListBox();
        }
        // Calculate checkbox state based on Tracy modules selection
        int selected_count = 0;
        int visible_count = static_cast<int>(tracy_modules.size());
        for (const auto &module : tracy_modules) {
            if (vector_utils::contains(config.tracy_advanced_profiling_modules, module))
                selected_count++;
        }

        bool all_selected = selected_count == visible_count;
        bool partial_selected = (selected_count > 0) && (selected_count < visible_count);

        // Set checkbox appearance based on state (indeterminate when partially selected)
        if (partial_selected) {
            ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, true);
        }

        bool selection_state = all_selected || partial_selected;
        if (ImGui::Checkbox("Select all##tracy", &selection_state)) {
            for (const auto &module : tracy_modules) {
                const bool module_existed = vector_utils::contains(config.tracy_advanced_profiling_modules, module);
                if (selection_state && !module_existed)
                    config.tracy_advanced_profiling_modules.push_back(module);
                else if (!selection_state && module_existed)
                    std::erase(config.tracy_advanced_profiling_modules, module);
            }
        }

        if (partial_selected) {
            ImGui::PopItemFlag();
        }
#endif // TRACY_ENABLE

        break;
    }
    default:
        break;
    }

    ImGui::ScrollWhenDragging();
    ImGui::EndChild();
    ImGui::SetCursorPosY(WINDOW_SIZE.y - TITLE_BAR_HEIGHT);
    ImGui::Separator();
    const ImVec2 FOOTER_BG_MIN(VIEWPORT_POS.x, VIEWPORT_POS.y + INFORMATION_BAR_HEIGHT + WINDOW_SIZE.y - TITLE_BAR_HEIGHT + 1.f);
    const ImVec2 FOOTER_BG_MAX(FOOTER_BG_MIN.x + WINDOW_SIZE.x, FOOTER_BG_MIN.y + TITLE_BAR_HEIGHT);
    draw_list->AddRectFilled(FOOTER_BG_MIN, FOOTER_BG_MAX, IM_COL32(11, 131, 0, 150.f));
    ImGui::SetCursorPos(ImVec2((WINDOW_SIZE.x / 2.f) - BUTTON_SIZE.x - (20.f * SCALE.x), WINDOW_SIZE.y - ((TITLE_BAR_HEIGHT + BUTTON_SIZE.y) / 2.f)));
    ImGui::SetWindowFontScale(1.f * RES_SCALE.y);

    const auto close_settings_dialog = [&]() {
        const auto is_app_running = !emuenv.io.app_path.empty() && !emuenv.kernel.is_threads_paused();
        show_settings_dialog = false;
        if (!is_app_running)
            gui.vita_area.home_screen = true;
        if (!emuenv.cfg.show_info_bar || is_app_running)
            gui.vita_area.information_bar = false;
    };
    if (ImGui::Button(common["close"].c_str(), BUTTON_SIZE))
        close_settings_dialog();
    ImGui::SameLine(0, 40.f * SCALE.x);
    const auto is_apply = !emuenv.io.app_path.empty() && (!is_custom_config || (emuenv.app_path == emuenv.io.app_path));
    const auto settings_affect_running_game = is_apply
        && (is_custom_config || !config::has_custom_config(emuenv.config_path, emuenv.io.app_path));
    const auto restart_required_settings = config::get_restart_required_settings(emuenv.cfg.current_config, config);
    const auto emulator_restart_required_settings = get_emulator_restart_required_settings(emuenv.cfg.current_config, config);
    const auto is_emulator_restart = settings_affect_running_game && !emulator_restart_required_settings.empty();
    const auto is_game_restart = settings_affect_running_game
        && !restart_required_settings.empty()
        && !is_emulator_restart;
    const char *button_label = lang.main_window["save_close"].c_str();
    if (is_apply) {
        if (is_emulator_restart)
            button_label = lang.main_window["save_emulator_restart"].c_str();
        else if (is_game_restart)
            button_label = lang.main_window["save_reboot"].c_str();
        else
            button_label = lang.main_window["save_apply"].c_str();
    }
    if (ImGui::Button(button_label, BUTTON_SIZE)) {
        app::SettingsCommitResult result;
        if (save_config(gui, emuenv, result)) {
            if (result.affected_running_game && !result.restart_required_settings.empty())
                app::request_in_process_launch(emuenv, AppLaunchRequest{
                                                           .app_path = emuenv.io.app_path,
                                                           .self_path = emuenv.self_path,
                                                           .argv = emuenv.cfg.app_args.empty() ? std::vector<std::string>{} : std::vector<std::string>{ emuenv.cfg.app_args },
                                                           .reason = AppLaunchReason::LoadExec,
                                                       });

            close_settings_dialog();
        } else {
            ImGui::OpenPopup("##settings_save_error");
        }
    }
    SetTooltipEx(lang.main_window["keep_changes"].c_str());
    if (ImGui::BeginPopupModal("##settings_save_error", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("%s", settings_save_error.c_str());
        if (ImGui::Button(common["close"].c_str()))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(3);

    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace gui

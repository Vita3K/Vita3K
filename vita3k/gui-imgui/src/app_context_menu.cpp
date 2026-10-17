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
#include <app/session_controller.h>
#include <config/config.h>
#include <config/state.h>
#include <config/version.h>
#include <dialog/state.h>
#include <gui-imgui/functions.h>
#include <io/state.h>
#include <io/vfs.h>
#include <packages/functions.h>
#include <renderer/state.h>

#include <packages/license.h>
#include <packages/sce_types.h>

#include <util/log.h>
#include <util/safe_time.h>
#include <util/string_utils.h>
#include <util/sysinfo.h>

#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_platform.h>
#undef main

#include <boost/algorithm/string/replace.hpp>

#ifdef _WIN32
#include <comdef.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <stb_image.h>

static bool png_to_ico(const fs::path &png, const fs::path &ico) {
    int w, h, n;
    unsigned char *data = stbi_load(png.string().c_str(), &w, &h, &n, 4);
    if (!data) {
        LOG_ERROR("Failed to load PNG '{}'", png.string());
        return false;
    }

    std::ofstream i(ico, std::ios::binary);
    if (!i.good()) {
        stbi_image_free(data);
        return false;
    }

    const uint16_t reserved = 0, type = 1, count = 1;
    const uint8_t width = (w >= 256) ? 0 : w;
    const uint8_t height = (h >= 256) ? 0 : h;
    const uint8_t colors = 0, reserved2 = 0;
    const uint16_t planes = 1, bpp = 32;
    const uint32_t imageOffset = 6 + 16;
    const uint32_t imageSize = 40 + (w * h * 4) + (((w + 31) / 32) * 4 * h);

    // ICO header
    i.write((char *)&reserved, 2);
    i.write((char *)&type, 2);
    i.write((char *)&count, 2);
    i.put(width);
    i.put(height);
    i.put(colors);
    i.put(reserved2);
    i.write((char *)&planes, 2);
    i.write((char *)&bpp, 2);
    i.write((char *)&imageSize, 4);
    i.write((char *)&imageOffset, 4);

    // BITMAPINFOHEADER
    const uint32_t headerSize = 40;
    const int32_t w32 = w, h32 = h * 2;
    const uint16_t planes2 = 1, bitcount = 32;
    const uint32_t compression = 0, imgSize = w * h * 4;
    const uint32_t zero = 0;

    i.write((char *)&headerSize, 4);
    i.write((char *)&w32, 4);
    i.write((char *)&h32, 4);
    i.write((char *)&planes2, 2);
    i.write((char *)&bitcount, 2);
    i.write((char *)&compression, 4);
    i.write((char *)&imgSize, 4);
    i.write((char *)&zero, 4);
    i.write((char *)&zero, 4);
    i.write((char *)&zero, 4);
    i.write((char *)&zero, 4);

    // Pixel data (bottom-up, BGRA)
    for (int y = h - 1; y >= 0; --y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t *px = &data[(y * w + x) * 4];
            const uint8_t bgra[4] = { px[2], px[1], px[0], px[3] };
            i.write((char *)bgra, 4);
        }
    }

    // AND mask
    const size_t andSize = (static_cast<size_t>(w + 31) / 32) * 4 * static_cast<size_t>(h);
    const std::vector<uint8_t> zeros(andSize, 0);
    i.write((char *)zeros.data(), zeros.size());

    stbi_image_free(data);
    return true;
}
#elif defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#elif defined(__linux__)
static fs::path get_desktop_path() {
    static fs::path desktop_path = []() -> fs::path {
        // get XDG_DESKTOP_DIR variable environment
        const char *xdg = std::getenv("XDG_DESKTOP_DIR");
        if (xdg && fs::exists(xdg))
            return fs::path(xdg);

        // Try fallback ~/Desktop
        const char *home = std::getenv("HOME");
        if (home) {
            fs::path d = fs::path(home) / "Desktop";
            if (fs::exists(d))
                return d;
        }

        return {};
    }();

    return desktop_path;
}
#elif defined(__APPLE__)
#include <gui-imgui/macos_helper.h>
#include <mach-o/dyld.h>
#endif

static fs::path get_exe_path() {
    static fs::path cached;
    if (!cached.empty())
        return cached;

#ifdef _WIN32
    wchar_t exe_path[MAX_PATH];
    if (GetModuleFileNameW(NULL, exe_path, MAX_PATH))
        cached = exe_path;
    else {
        LOG_ERROR("Failed to get executable path");
        return fs::path();
    }
#elif defined(__APPLE__)
    char exe_path[PATH_MAX];
    uint32_t size = sizeof(exe_path);

    if (_NSGetExecutablePath(exe_path, &size) != 0) {
        LOG_ERROR("Failed to get executable path");
        return fs::path();
    }

    // Resolving the path (important)
    char resolved[PATH_MAX];
    if (realpath(exe_path, resolved) != nullptr)
        cached = resolved;
    else
        cached = exe_path; // fallback
#else // Linux / Others
    char exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len != -1) {
        exe_path[len] = '\0';
        cached = exe_path;
    } else {
        LOG_ERROR("Failed to get executable path");
        return fs::path();
    }
#endif

    return cached;
}

namespace gui {

static void create_app_icon(EmuEnvState &emuenv, const fs::path &app_path, const std::string &title_id) {
    // Get title ID and icon path
    const fs::path png_path = vfs::resolve_app_path(emuenv.vita_fs_path, app_path.string(), "sce_sys/icon0.png", title_id);

    if (!fs::exists(png_path))
        return; // skip, will use exe icon

    // Create icons directory if not exist
    const fs::path icon_dir = emuenv.cache_path / "icons";
    fs::create_directories(icon_dir);

    // Create icon in appropriate format
    fs::path icon_path = icon_dir / app_path.stem();
#ifdef _WIN32
    icon_path += ".ico";
    if (!png_to_ico(png_path, icon_path))
#elif defined(__linux__)
    icon_path += ".png";
    if (!fs::copy_file(png_path, icon_path, fs::copy_options::overwrite_existing))
#elif defined(__APPLE__)
    icon_path += ".icns";
    if (!png_to_icns(png_path, icon_path))
#endif
        LOG_ERROR("Failed to create icon for app '{}", title_id);
}

static bool has_shortcut_support() {
#if defined(__linux__) && !defined(__ANDROID__)
    static bool is_supported = []() -> bool {
        // Not supported if running in an AppImage
        if (std::getenv("APPIMAGE") != nullptr)
            return false;

        // Get the desktop path
        const fs::path desktop = get_desktop_path();

        // Desktop should not be empty
        if (desktop.empty())
            return false;

        // Desktop should not be empty or equal to home directory
        const char *home_cstr = std::getenv("HOME");
        if ((home_cstr != nullptr) && (desktop == fs::path(home_cstr)))
            return false;

        return true;
    }();

    return is_supported;
#else
    return true;
#endif
}

static void create_shortcut(EmuEnvState &emuenv, const std::string &app_path, const std::string &app_name) {
    const fs::path exe_path = get_exe_path();
    fs::path icon_path = emuenv.cache_path / "icons" / fs::path(app_path).stem();
#ifdef _WIN32
    bool initialized = false;
    // Initialize COM library
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        LOG_ERROR("COM initialization failed: {}", _com_error(hr).ErrorMessage());
        if (hr != RPC_E_CHANGED_MODE)
            return;
    } else {
        initialized = true;
    }

    // Create IShellLink instance
    Microsoft::WRL::ComPtr<IShellLinkW> psl;
    hr = CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&psl));
    if (FAILED(hr)) {
        LOG_ERROR("Failed to create IShellLink instance: {:#X}", hr);
        if (initialized)
            CoUninitialize();
        return;
    }

    // Set executable path, arguments and working directory
    psl->SetPath(exe_path.wstring().c_str());
    const std::wstring args = L"-r " + std::wstring(app_path.begin(), app_path.end());
    psl->SetArguments(args.c_str());
    psl->SetWorkingDirectory(exe_path.parent_path().wstring().c_str());

    // Set icon location
    icon_path += ".ico";
    if (fs::exists(icon_path))
        psl->SetIconLocation(icon_path.wstring().c_str(), 0);
    else
        psl->SetIconLocation(exe_path.wstring().c_str(), 0);

    // Get desktop folder path
    wchar_t desktop[MAX_PATH];
    hr = SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desktop);
    if (FAILED(hr)) {
        LOG_ERROR("Failed to get desktop path: {:#X}", hr);
        if (initialized)
            CoUninitialize();
        return;
    }
    const fs::path shortcut = fs::path(desktop) / (app_name + ".lnk");

    // Get IPersistFile interface to save shortcut
    Microsoft::WRL::ComPtr<IPersistFile> ppf;
    hr = psl.As(&ppf);
    if (FAILED(hr)) {
        LOG_ERROR("QueryInterface for IPersistFile failed: {:#X}", hr);
        if (initialized)
            CoUninitialize();
        return;
    }

    // Save the shortcut file
    hr = ppf->Save(shortcut.wstring().c_str(), TRUE);
    if (FAILED(hr))
        LOG_ERROR("Failed to save shortcut '{}': {:#X}", shortcut.string(), hr);
    else
        LOG_INFO("Shortcut created successfully at '{}'", shortcut.string());

    // Release interfaces and uninitialize COM if needed
    if (initialized)
        CoUninitialize();
#elif defined(__ANDROID__)
    // retrieve the JNI environment.
    JNIEnv *env = reinterpret_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());

    // retrieve the Java instance of the SDLActivity
    jobject activity = reinterpret_cast<jobject>(SDL_GetAndroidActivity());

    // find the Java class of the activity. It should be SDLActivity or a subclass of it.
    jclass clazz(env->GetObjectClass(activity));

    // find the identifier of the method to call
    jmethodID method_id = env->GetMethodID(clazz, "createShortcut", "(Ljava/lang/String;Ljava/lang/String;)Z");
    jstring j_app_path = env->NewStringUTF(app_path.data());
    jstring j_app_name = env->NewStringUTF(app_name.data());

    jboolean result = env->CallBooleanMethod(activity, method_id, j_app_path, j_app_name);

    // clean up the local references.
    env->DeleteLocalRef(j_app_name);
    env->DeleteLocalRef(j_app_path);
    env->DeleteLocalRef(activity);
    env->DeleteLocalRef(clazz);

    if (result)
        SDL_ShowAndroidToast("Shortcut successfully created!", 0, -1, 0, 0);
    else
        SDL_ShowAndroidToast("Failed to create shortcut.", 1, -1, 0, 0);
#elif defined(__linux__)
    // Linux: create a .desktop file on desktop
    const fs::path desktop_path = get_desktop_path();
    const fs::path shortcut = desktop_path / (app_name + ".desktop");
    std::ofstream f(shortcut);
    if (!f.is_open()) {
        LOG_ERROR("Failed to create shortcut '{}'", shortcut.string());
        return;
    }

    icon_path += ".png";
    f << "[Desktop Entry]\n"
         "Type=Application\n"
         "Name="
      << app_name << "\n"
                     "Exec="
      << '"' << exe_path.string() << '"' << " -r " << app_path << "\n"
                                                                  "Icon="
      << (fs::exists(icon_path) ? icon_path.string() : exe_path.string()) << "\n"
                                                                             "Categories=Game;Emulator;X-None;\n";

    f.close();
    fs::permissions(shortcut, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
    LOG_INFO("Linux shortcut created successfully at '{}'", shortcut.string());
#elif defined(__APPLE__)
    const auto desktop = get_desktop_path();

    if (desktop.empty()) {
        LOG_ERROR("Failed to retrieve desktop path");
        return;
    }

    const fs::path app_bundle = desktop / (app_name + ".app");
    const fs::path contents_dir = app_bundle / "Contents";
    const fs::path macos_dir = contents_dir / "MacOS";
    const fs::path resources_dir = contents_dir / "Resources";

    // Check whether shortcut is already exist and remove existing one
    if (fs::exists(app_bundle))
        fs::remove_all(app_bundle);

    // Create necessary directories
    fs::create_directories(macos_dir);
    fs::create_directories(resources_dir);

    // Create launcher script
    if (!create_launcher(get_exe_path(), macos_dir, app_path)) {
        LOG_ERROR("Failed to create launcher script");
        fs::remove_all(app_bundle);
        return;
    }

    // Create info.plist
    if (!create_info_plist(contents_dir, app_name, app_path)) {
        LOG_ERROR("Failed to create info.plist");
        fs::remove_all(app_bundle);
        return;
    }

    // Copy icns
    icon_path += ".icns";
    if (fs::exists(icon_path))
        fs::copy_file(icon_path, resources_dir / "icon.icns", fs::copy_options::overwrite_existing);
    else
        fs::copy_file(emuenv.static_assets_path / "Vita3K.icns", resources_dir / "icon.icns", fs::copy_options::overwrite_existing);

    LOG_INFO("macOS app bundle shortcut created successfully at '{}'", app_bundle.string());
#endif
}

static std::string get_time_app_used(GuiState &gui, const int64_t &time_used) {
    constexpr uint32_t one_min = 60;
    constexpr uint32_t one_hour = one_min * 60;
    constexpr uint32_t twenty_four_hours = 24;
    constexpr uint32_t one_day = one_hour * twenty_four_hours;
    constexpr uint32_t seven_days = 7;
    constexpr uint32_t one_week = one_day * seven_days;

    auto &lang = gui.lang.app_context.time_used;

    if (time_used < one_min)
        return fmt::format(fmt::runtime(lang["time_used_seconds"]), time_used);
    else {
        const std::chrono::seconds sec(time_used);
        const uint32_t minutes = std::chrono::duration_cast<std::chrono::minutes>(sec).count() % one_min;
        const uint32_t seconds = sec.count() % one_min;
        if (time_used < one_hour)
            return fmt::format(fmt::runtime(lang["time_used_minutes"]), minutes, seconds);
        else {
            const uint32_t count_hours = std::chrono::duration_cast<std::chrono::hours>(sec).count();
            if (time_used < one_day)
                return fmt::format(fmt::runtime(lang["time_used_hours"]), count_hours, minutes, seconds);
            else {
                const uint32_t count_days = count_hours / twenty_four_hours;
                const uint32_t hours_per_day = count_hours - (count_days * twenty_four_hours);
                if (time_used < one_week)
                    return fmt::format(fmt::runtime(lang["time_used_days"]), count_days, hours_per_day, minutes, seconds);
                else {
                    const uint32_t count_weeks = count_days / seven_days;
                    const uint32_t count_days_week = count_days - (count_weeks * seven_days);
                    return fmt::format(fmt::runtime(lang["time_used_weeks"]), count_weeks, count_days_week, hours_per_day, minutes, seconds);
                }
            }
        }
    }
}

void delete_app(GuiState &gui, EmuEnvState &emuenv, const std::string &app_path, app::AppSessionController *session) {
    const auto APP_INDEX = get_app_index(gui, emuenv, app_path);
    if (!APP_INDEX) {
        LOG_ERROR("Failed to delete app '{}': App index not found", app_path);
        return;
    }

    const std::string deleted_app_path = app_path;
    const bool is_running = session && session->has_active_session() && emuenv.io.app_path == deleted_app_path;
    if (is_running) {
        if (!gui.pending_app_deletion.empty()) {
            LOG_WARN("Cannot delete '{}': app '{}' is already pending deletion.", deleted_app_path, gui.pending_app_deletion);
            return;
        }
        gui.pending_app_deletion = deleted_app_path;
    }

    if (is_running || (gui.live_area_app_closing != deleted_app_path && get_live_area_current_open_apps_list_index(gui, deleted_app_path) != gui.live_area_current_open_apps_list.end())) {
        const auto home_screen = gui.vita_area.home_screen;
        const auto information_bar = gui.vita_area.information_bar;
        close_live_area_app(gui, emuenv, deleted_app_path);
        if (gui.vita_area.content_manager) {
            gui.vita_area.home_screen = home_screen;
            gui.vita_area.information_bar = information_bar;
        }
    }
    if (is_running)
        return;

    const auto title_id = APP_INDEX->title_id;
    if (!app::delete_app(emuenv, deleted_app_path))
        return;

    if (gui.app_selector.vita_apps_icon.contains(deleted_app_path))
        gui.app_selector.vita_apps_icon.erase(deleted_app_path);

    erase_app_notice(gui, title_id);
    save_notice_list(emuenv);
}

void open_path(const std::string &path) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        LOG_ERROR("Cannot open an empty path or a path containing a null byte.");
        return;
    }

    std::string url = path;
    if (!path.starts_with("http://") && !path.starts_with("https://")) {
        std::error_code error;
        const auto absolute_path = fs::absolute(fs_utils::utf8_to_path(path), error);
        if (error) {
            LOG_ERROR("Failed to resolve path '{}': {}", path, error.message());
            return;
        }
        const auto filename = fs_utils::path_to_utf8(fs_utils::generic_path(absolute_path));
#ifdef _WIN32
        url = filename.starts_with("//") ? "file:" : "file:///";
#else
        url = "file://";
#endif
        constexpr char hex[] = "0123456789ABCDEF";
        for (const unsigned char ch : filename) {
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/' || ch == ':') {
                url += static_cast<char>(ch);
            } else {
                url += '%';
                url += hex[ch >> 4];
                url += hex[ch & 0x0F];
            }
        }
    }

    if (!SDL_OpenURL(url.c_str()))
        LOG_ERROR("Failed to open '{}': {}", path, SDL_GetError());
}

void draw_app_context_menu(GuiState &gui, EmuEnvState &emuenv, const std::string &app_path, app::AppSessionController *session) {
    static std::string context_dialog;

    const auto APP_INDEX = get_app_index(gui, emuenv, app_path);
    if (!APP_INDEX)
        return;
    const auto &title_id = APP_INDEX->title_id;

    const auto APP_PATH = vfs::get_app_base_path(emuenv.vita_fs_path, app_asset_path(app_path));
    const auto SAVE_DATA_PATH{ emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "savedata" / APP_INDEX->savedata };
    const auto PATCH_PATH{ emuenv.shared_path / "patch" / title_id };
    const auto UPDATE_PATH{ emuenv.vita_fs_path / "ux0/patch" / title_id };
    const auto ADDCONT_PATH{ emuenv.vita_fs_path / "ux0/addcont" / APP_INDEX->addcont };
    const auto LICENSE_PATH{ emuenv.vita_fs_path / "ux0/license/app" / title_id };
    const auto MANUAL_PATH = vfs::resolve_app_path(emuenv.vita_fs_path, app_asset_path(app_path), "sce_sys/manual", title_id);
    const auto SHADER_CACHE_PATH{ emuenv.cache_path / "shaders" / title_id };
    const auto SHADER_LOG_PATH{ emuenv.cache_path / "shaderlog" / title_id };
    const auto EXPORT_TEXTURES_PATH{ emuenv.shared_path / "textures/export" / title_id };
    const auto IMPORT_TEXTURES_PATH{ emuenv.shared_path / "textures/import" / title_id };
    const auto APP_DATABASE_PATH{ emuenv.vita_fs_path / "ur0/shell/db/app.db" };
    const auto UX0_APPMETA_PATH{ emuenv.vita_fs_path / "ux0/appmeta" / title_id };
    const auto ISSUES_URL = "https://github.com/Vita3K/compatibility/issues";

    const ImVec2 display_size(sdl::get_viewport().logical_width, sdl::get_viewport().logical_height);
    const auto RES_SCALE = ImVec2(sdl::get_viewport().scale_x, sdl::get_viewport().scale_y);

    const auto is_12_hour_format = emuenv.cfg.sys_time_format == SCE_SYSTEM_PARAM_TIME_FORMAT_12HOUR;

    auto &lang = gui.lang.app_context;
    auto &app_str = gui.lang.content_manager.application;
    auto &savedata_str = gui.lang.content_manager.saved_data;
    auto &common = gui.lang.common.main;
    const auto &delete_saved_data = ::lang::get(::lang::str::delete_saved_data);
    auto &lang_compat = gui.lang.compatibility;
    auto &textures = gui.lang.settings_dialog.gpu;

    const auto is_commercial_app = title_id.starts_with("PCS") || (title_id == "NPXS10007");
    const auto is_emulated_app = is_emu_app(app_path);
    const auto is_shell = is_shell_app(app_path);
    const bool is_installed_app = !title_id.empty() && title_id.size() <= 32
        && title_id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos
        && APP_INDEX->path == "ux0:app/" + title_id;
    const auto draw_custom_config_menu = [&] {
        if (!ImGui::BeginMenu(lang.custom_config["title"].c_str()))
            return;
        if (!config::has_custom_config(emuenv.config_path, app_path)) {
            if (ImGui::MenuItem(lang.custom_config["create"].c_str(), nullptr, &gui.configuration_menu.custom_settings_dialog))
                init_config(gui, emuenv, app_path);
        } else {
            if (ImGui::MenuItem(lang.custom_config["edit"].c_str(), nullptr, &gui.configuration_menu.custom_settings_dialog))
                init_config(gui, emuenv, app_path);
            if (ImGui::MenuItem(lang.custom_config["remove"].c_str()))
                config::delete_custom_config(emuenv.config_path, app_path);
        }
        ImGui::EndMenu();
    };
    const bool update_in_use = session && session->has_active_session()
        && (emuenv.io.app_path == app_path || emuenv.io.title_id == title_id);
    const auto has_state_report = gui.compat.compat_db_loaded && gui.compat.app_compat_db.contains(title_id);
    const auto compat_state = has_state_report ? gui.compat.app_compat_db[title_id].state : compat::UNKNOWN;
    const auto compat_state_color = compatibility_color(compat_state);
    const auto &compat_state_str = has_state_report ? lang_compat.states[compat_state] : lang_compat.states[compat::UNKNOWN];

    // App Context Menu
    if (ImGui::BeginPopupContextItem("##app_context_menu")) {
        ImGui::SetWindowFontScale(1.1f);
        const auto &START_STR = app_path == emuenv.io.app_path ? gui.lang.live_area.main["continue"] : gui.lang.live_area.main["start"];
        if (ImGui::MenuItem(START_STR.c_str()))
            pre_run_app(gui, emuenv, app_path, session);
        if (!is_emulated_app && !is_shell) {
            if (ImGui::BeginMenu(lang_compat.name.c_str())) {
                if (!is_commercial_app || !gui.compat.compat_db_loaded) {
                    if (ImGui::MenuItem(lang.compat["check_app_state"].c_str())) {
                        const std::string compat_url = is_commercial_app ? "https://vita3k.org/compatibility?g=" + title_id : "https://github.com/Vita3K/homebrew-compatibility/issues?q=" + APP_INDEX->title;
                        open_path(compat_url);
                    }
                } else {
                    ImGui::Spacing();
                    TextColoredCentered(compat_state_color, compat_state_str.c_str());
                    ImGui::Spacing();
                    if (has_state_report) {
                        tm updated_at_tm = {};
                        SAFE_LOCALTIME(&gui.compat.app_compat_db[title_id].updated_at, &updated_at_tm);
                        auto UPDATED_AT = get_date_time(gui, emuenv, updated_at_tm);
                        ImGui::Spacing();
                        TextColoredCentered(GUI_COLOR_TEXT, fmt::format("{} {} {} {}", lang.info["updated"].c_str(), UPDATED_AT[DateTime::DATE_MINI], UPDATED_AT[DateTime::CLOCK], is_12_hour_format ? UPDATED_AT[DateTime::DAY_MOMENT] : "").c_str());
                    }
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();
                    if (has_state_report) {
                        const auto copy_vita3k_summary = [&]() {
                            const auto vita3k_summary = fmt::format(
                                "# Vita3K summary\n- Version: {}\n- Build number: {}\n- Commit hash: https://github.com/vita3k/vita3k/commit/{}\n- GPU backend: {}",
                                app_version, app_number, app_hash, emuenv.cfg.backend_renderer);
                            ImGui::LogToClipboard();
                            ImGui::LogText("%s", vita3k_summary.c_str());
                            ImGui::LogFinish();
                        };
                        if (ImGui::MenuItem(lang.compat["copy_vita3k_summary"].c_str()))
                            copy_vita3k_summary();
                        if (ImGui::MenuItem(lang.compat["open_state_report"].c_str())) {
                            open_path(fmt::format("{}/{}", ISSUES_URL, gui.compat.app_compat_db[title_id].issue_id));
                        }
                    } else {
#ifndef __ANDROID__
                        if (ImGui::MenuItem(lang.compat["create_state_report"].c_str())) {
                            // Create body of state report

                            // Encode title for URL
                            const auto encode_title_url = [](std::string title) {
                                const std::map<std::string, std::string> replace_map = {
                                    { "#", "%23" },
                                    { "&", "%26" },
                                    { "+", "%2B" },
                                    { ";", "%3B" }
                                    // Add other replacement associations here if necessary.
                                };

                                // Replace all occurrences found in title
                                for (const auto &[replace, with] : replace_map) {
                                    boost::replace_all(title, replace, with);
                                }

                                return title;
                            };
                            const auto title = encode_title_url(APP_INDEX->title);

                            // Create App summary
                            const auto app_summary = fmt::format(
                                "%23 App summary%0A- App name: {}%0A- App serial: {}%0A- App version: {}",
                                title, title_id, APP_INDEX->app_ver);

                            // Create Vita3K summary
                            const auto vita3k_summary = fmt::format(
                                "%23 Vita3K summary%0A- Version: {}%0A- Build number: {}%0A- Commit hash: https://github.com/vita3k/vita3k/commit/{}%0A- GPU backend: {}",
                                app_version, app_number, app_hash, emuenv.cfg.backend_renderer);

#ifdef _WIN32
                            const auto user = std::getenv("USERNAME");
#else
                            auto user = std::getenv("USER");
#endif // _WIN32

                            // Test environment summary
                            const auto test_env_summary = fmt::format(
                                "%23 Test environment summary%0A- Tested by: {} <!-- Change your username if is needed -->%0A- OS: {}%0A- CPU: {}%0A- GPU: {}%0A- RAM: {} GB",
                                user ? user : "?", SDL_GetPlatform(), util::get_system_info(), emuenv.renderer->get_gpu_name(), SDL_GetSystemRAM() / 1000);

                            const auto rest_of_body = "%23 Issues%0A<!-- Summary of problems -->%0A%0A%23 Screenshots%0A![image](https://?)%0A%0A%23 Log%0A%0A%23 Recommended labels%0A<!-- See https://github.com/Vita3K/compatibility/labels -->%0A- A?%0A- B?%0A- C?";

                            open_path(fmt::format(
                                "{}/new?assignees=&labels=&projects=&template=1-ISSUE_TEMPLATE.md&title={} [{}]&body={}%0A%0A{}%0A%0A{}%0A%0A{}",
                                ISSUES_URL, title, title_id, app_summary, vita3k_summary, test_env_summary, rest_of_body));
                        }
#endif // ANDROID
                    }
                }
                if (is_commercial_app && ImGui::MenuItem(lang.compat["update_database"].c_str()))
                    load_and_update_compat_vita_apps(gui, emuenv);

                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu(lang.copy_app_info["title"].c_str())) {
                if (ImGui::MenuItem(lang.copy_app_info["name_and_id"].c_str())) {
                    ImGui::LogToClipboard();
                    ImGui::LogText("%s [%s]", APP_INDEX->title.c_str(), title_id.c_str());
                    ImGui::LogFinish();
                }
                if (ImGui::MenuItem(lang.info["name"].c_str())) {
                    ImGui::LogToClipboard();
                    ImGui::LogText("%s", APP_INDEX->title.c_str());
                    ImGui::LogFinish();
                }
                if (ImGui::MenuItem(lang.info["title_id"].c_str())) {
                    ImGui::LogToClipboard();
                    ImGui::LogText("%s", title_id.c_str());
                    ImGui::LogFinish();
                }
                if (ImGui::MenuItem(lang.copy_app_info["app_summary"].c_str())) {
                    ImGui::LogToClipboard();
                    ImGui::LogText("# App summary\n- App name: %s\n- App serial: %s\n- App version: %s", APP_INDEX->title.c_str(), title_id.c_str(), APP_INDEX->app_ver.c_str());
                    ImGui::LogFinish();
                }
                ImGui::EndMenu();
            }
            if (has_shortcut_support() && ImGui::MenuItem(lang.main["create_shortcut"].c_str())) {
                create_app_icon(emuenv, app_path, title_id);
                create_shortcut(emuenv, app_path, string_utils::remove_special_chars(APP_INDEX->title));
            }
            draw_custom_config_menu();
#ifndef ANDROID
            if (ImGui::BeginMenu(lang.path["open_folder"].c_str())) {
                if (ImGui::MenuItem(app_str["title"].c_str()))
                    open_path(fs_utils::path_to_utf8(APP_PATH));
                if (fs::exists(SAVE_DATA_PATH) && ImGui::MenuItem(savedata_str["title"].c_str()))
                    open_path(fs_utils::path_to_utf8(SAVE_DATA_PATH));
                if (fs::is_directory(UPDATE_PATH) && ImGui::MenuItem(lang.live_area["update"].c_str()))
                    open_path(fs_utils::path_to_utf8(UPDATE_PATH));
                if (fs::exists(PATCH_PATH) && ImGui::MenuItem(lang.path["patch"].c_str()))
                    open_path(fs_utils::path_to_utf8(PATCH_PATH));
                if (fs::exists(ADDCONT_PATH) && ImGui::MenuItem(lang.path["addcont"].c_str()))
                    open_path(fs_utils::path_to_utf8(ADDCONT_PATH));
                if (fs::exists(LICENSE_PATH) && ImGui::MenuItem(lang.path["license"].c_str()))
                    open_path(fs_utils::path_to_utf8(LICENSE_PATH));
                if (fs::exists(SHADER_CACHE_PATH) && ImGui::MenuItem(lang.path["shaders_cache"].c_str()))
                    open_path(fs_utils::path_to_utf8(SHADER_CACHE_PATH));
                if (fs::exists(SHADER_LOG_PATH) && ImGui::MenuItem(lang.path["shaders_log"].c_str()))
                    open_path(fs_utils::path_to_utf8(SHADER_LOG_PATH));
                if (fs::exists(EXPORT_TEXTURES_PATH) && ImGui::MenuItem(textures["export_textures"].c_str()))
                    open_path(fs_utils::path_to_utf8(EXPORT_TEXTURES_PATH));
                if (fs::exists(IMPORT_TEXTURES_PATH) && ImGui::MenuItem(textures["import_textures"].c_str()))
                    open_path(fs_utils::path_to_utf8(IMPORT_TEXTURES_PATH));
                ImGui::EndMenu();
            }
#endif

            if (!emuenv.cfg.show_live_area_screen && ImGui::BeginMenu("Live Area")) {
                bool is_live_area = gui.live_area_app_current_open >= 0;
                if (ImGui::MenuItem("Live Area", nullptr, &is_live_area))
                    open_live_area(gui, emuenv, app_path);
                if (has_live_area_update(gui, app_path, title_id) && ImGui::MenuItem(lang.live_area["update"].c_str()))
                    process_live_area_update(gui, emuenv, app_path);
                if (ImGui::MenuItem(common["search"].c_str(), nullptr))
                    open_search(APP_INDEX->title);
                if (fs::exists(MANUAL_PATH) && !fs::is_empty(MANUAL_PATH) && ImGui::MenuItem(lang.live_area["manual"].c_str(), nullptr))
                    open_manual(gui, emuenv, app_path);
                if (ImGui::MenuItem(gui.lang.home_screen["refresh"].c_str()))
                    refresh_and_check_patch(gui, emuenv, app_path);
                if (title_id.starts_with("PCS") && ImGui::MenuItem(gui.lang.online_storage["online_storage"].c_str()))
                    open_online_storage(gui, emuenv, title_id);
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu(::lang::get(::lang::str::delete_).c_str())) {
                if (is_installed_app && title_id != "NPXS10007" && ImGui::MenuItem(app_str["title"].c_str()))
                    context_dialog = lang.deleting["delete_app"];
                if (fs::exists(SAVE_DATA_PATH) && ImGui::MenuItem(savedata_str["title"].c_str()))
                    context_dialog = delete_saved_data;
                if (fs::is_directory(UPDATE_PATH) && ImGui::MenuItem(lang.live_area["update"].c_str(), nullptr, false, !update_in_use))
                    context_dialog = lang.deleting["delete_update"];
                if (fs::exists(PATCH_PATH) && ImGui::MenuItem(lang.path["patch"].c_str()))
                    context_dialog = lang.deleting["delete_patch"];
                if (fs::exists(ADDCONT_PATH) && ImGui::MenuItem(lang.path["addcont"].c_str()))
                    context_dialog = lang.deleting["delete_addcont"];
                if (fs::exists(LICENSE_PATH) && ImGui::MenuItem(lang.path["license"].c_str()))
                    context_dialog = lang.deleting["delete_license"];
                if (fs::exists(SHADER_CACHE_PATH) && ImGui::MenuItem(lang.path["shaders_cache"].c_str()))
                    fs::remove_all(SHADER_CACHE_PATH);
                if (fs::exists(SHADER_LOG_PATH) && ImGui::MenuItem(lang.path["shaders_log"].c_str()))
                    fs::remove_all(SHADER_LOG_PATH);
                if (fs::exists(EXPORT_TEXTURES_PATH) && ImGui::MenuItem(textures["export_textures"].c_str()))
                    fs::remove_all(EXPORT_TEXTURES_PATH);
                if (fs::exists(IMPORT_TEXTURES_PATH) && ImGui::MenuItem(textures["import_textures"].c_str()))
                    fs::remove_all(IMPORT_TEXTURES_PATH);
                ImGui::EndMenu();
            }

            if (is_installed_app && ImGui::BeginMenu(lang.shell["title"].c_str())) {
                if (ImGui::MenuItem(lang.shell["create_appmeta"].c_str(), nullptr, false, !update_in_use)) {
                    const auto type = fs::exists(UPDATE_PATH) ? AppmetaInstallType::Patch : AppmetaInstallType::Application;
                    if (create_appmeta(emuenv.io, emuenv.vita_fs_path, title_id, type,
                            AppmetaFormat::Protected))
                        init_user_app(gui, emuenv, app_path);
                }
                const bool has_appmeta = fs::exists(UX0_APPMETA_PATH);
                if (ImGui::MenuItem(lang.shell["delete_appmeta"].c_str(), nullptr, false, has_appmeta)) {
                    std::error_code ux0_error;
                    fs::remove_all(UX0_APPMETA_PATH, ux0_error);
                    if (ux0_error)
                        LOG_ERROR("Failed to delete ux0 appmeta for '{}': {}", title_id, ux0_error.message());
                }
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu(lang.other["title"].c_str())) {
                if (ImGui::MenuItem("Decrypt all SELF")) {
                    if (!emuenv.license.rif.contains(title_id))
                        get_license(emuenv, title_id, APP_INDEX->content_id);
                    decrypt_selfs(APP_PATH, emuenv.cache_path,
                        reinterpret_cast<const uint8_t *>(emuenv.license.rif[title_id].key1));
                }
                if (ImGui::MenuItem(lang.other["reset_last_time_played"].c_str())) {
                    app::reset_last_time_app_used(emuenv, app_path);
                    gui.app_selector.is_app_list_sorted = false;
                }
                ImGui::EndMenu();
            }

            if ((fs::exists(APP_PATH / "sce_sys/changeinfo") || fs::exists(UPDATE_PATH / "sce_sys/changeinfo"))
                && ImGui::MenuItem(lang.main["update_history"].c_str())) {
                if (!get_local_update_history(gui, emuenv, app_path, title_id))
                    push_update_notification(gui, title_id, {}, lang.main["history_unavailable"]);
            }
        }
        if (is_shell) {
            draw_custom_config_menu();
            if ((fs::exists(SHADER_CACHE_PATH) || fs::exists(APP_DATABASE_PATH))
                && ImGui::BeginMenu(::lang::get(::lang::str::delete_).c_str())) {
                if (fs::exists(SHADER_CACHE_PATH) && ImGui::MenuItem(lang.path["shaders_cache"].c_str())) {
                    std::error_code error;
                    fs::remove_all(SHADER_CACHE_PATH, error);
                    if (error)
                        LOG_ERROR("Failed to delete shader cache at '{}': {}", SHADER_CACHE_PATH, error.message());
                }
                if (fs::exists(APP_DATABASE_PATH) && ImGui::MenuItem(lang.path["app_database"].c_str())) {
                    std::error_code error;
                    fs::remove(APP_DATABASE_PATH, error);
                    if (error)
                        LOG_ERROR("Failed to delete app database at '{}': {}", APP_DATABASE_PATH, error.message());
                }
                ImGui::EndMenu();
            }
        }
        if (!is_shell && ImGui::MenuItem(lang.info["title"].c_str(), nullptr, &gui.vita_area.app_information)) {
            if (!is_emulated_app) {
                get_app_info(gui, emuenv, app_path);
                const auto app_size = get_app_size(gui, emuenv, app_path);
                gui.app_selector.app_info.size = app_size;
            }
            gui.vita_area.information_bar = false;
        }
        ImGui::EndPopup();
    }

    const auto SCALE = ImVec2(RES_SCALE.x * sdl::get_viewport().manual_dpi_scale,
        RES_SCALE.y * sdl::get_viewport().manual_dpi_scale);
    const auto WINDOW_SIZE = ImVec2(756.0f * SCALE.x, 436.0f * SCALE.y);

    const auto BUTTON_SIZE = ImVec2(320.f * SCALE.x, 46.f * SCALE.y);
    const auto PUPOP_ICON_SIZE = ImVec2(96.f * SCALE.x, 96.f * SCALE.y);
    const auto INFO_ICON_SIZE = ImVec2(128.f * SCALE.x, 128.f * SCALE.y);

    // Context Dialog
    if (!context_dialog.empty()) {
        ImGui::SetNextWindowPos(ImVec2(sdl::get_viewport().logical_x, sdl::get_viewport().logical_y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(display_size, ImGuiCond_Always);
        ImGui::Begin("##context_dialog", nullptr, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::SetNextWindowBgAlpha(0.999f);
        ImGui::SetNextWindowPos(ImVec2(sdl::get_viewport().logical_x + (display_size.x / 2.f) - (WINDOW_SIZE.x / 2.f),
                                    sdl::get_viewport().logical_y + (display_size.y / 2.f) - (WINDOW_SIZE.y / 2.f)),
            ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.f * SCALE.x);
        ImGui::BeginChild("##context_dialog_child", WINDOW_SIZE, ImGuiChildFlags_Borders, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.f * SCALE.x);
        // Delete Data
        const auto ICON_MARGIN = 24.f * SCALE.y;
        if (const auto app_icon = get_app_icon(gui, app_path)) {
            ImGui::SetCursorPos(ImVec2((WINDOW_SIZE.x / 2.f) - (PUPOP_ICON_SIZE.x / 2.f), ICON_MARGIN));
            const auto POS_MIN = ImGui::GetCursorScreenPos();
            const ImVec2 POS_MAX(POS_MIN.x + PUPOP_ICON_SIZE.x, POS_MIN.y + PUPOP_ICON_SIZE.y);
            ImGui::GetWindowDrawList()->AddImageRounded(*app_icon, POS_MIN, POS_MAX, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, PUPOP_ICON_SIZE.x * SCALE.x, ImDrawFlags_RoundCornersAll);
        }
        ImGui::SetWindowFontScale(1.6f * RES_SCALE.x);
        ImGui::SetCursorPosY(ICON_MARGIN + PUPOP_ICON_SIZE.y + (4.f * SCALE.y));
        TextColoredCentered(GUI_COLOR_TEXT, APP_INDEX->stitle.c_str());
        ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
        ImGui::SetCursorPosY((WINDOW_SIZE.y / 2) + 10);
        TextColoredCentered(GUI_COLOR_TEXT, context_dialog.c_str(), 54.f * SCALE.x);
        if (context_dialog == lang.deleting["delete_app"])
            SetTooltipEx(lang.deleting["delete_app_description"].c_str());
        ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
        ImGui::SetCursorPos(ImVec2((WINDOW_SIZE.x / 2) - (BUTTON_SIZE.x + (20.f * SCALE.x)), WINDOW_SIZE.y - BUTTON_SIZE.y - (24.0f * SCALE.y)));
        if (ImGui::Button(::lang::get(::lang::str::cancel).c_str(), BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle)) {
            context_dialog.clear();
        }
        ImGui::SameLine();
        ImGui::SetCursorPosX((WINDOW_SIZE.x / 2.f) + (20.f * SCALE.x));
        if (ImGui::Button(::lang::get(::lang::str::ok).c_str(), BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_cross)) {
            if (context_dialog == lang.deleting["delete_app"])
                delete_app(gui, emuenv, app_path, session);
            if (context_dialog == delete_saved_data)
                fs::remove_all(SAVE_DATA_PATH);
            if (context_dialog == lang.deleting["delete_patch"]) {
                std::error_code error;
                fs::remove_all(PATCH_PATH, error);
                if (error)
                    LOG_ERROR("Failed to delete patch at '{}': {}", PATCH_PATH, error.message());
            } else if (context_dialog == lang.deleting["delete_update"]) {
                if (update_in_use) {
                    LOG_WARN("Cannot delete update for '{}': application is running.", title_id);
                } else {
                    const std::string target_path = app_path;
                    destroy_update_check_thread(gui);
                    std::error_code error;
                    fs::remove_all(UPDATE_PATH, error);
                    if (error)
                        LOG_ERROR("Failed to delete update at '{}': {}", UPDATE_PATH, error.message());
                    init_user_app(gui, emuenv, target_path);
                    refresh_live_area(gui, emuenv, target_path);
                    const auto refreshed = get_app_index(gui, emuenv, target_path);
                    if (refreshed) {
                        const bool has_update = check_has_patch(emuenv, refreshed->title_id, refreshed->app_ver).value_or(false);
                        std::lock_guard lock(gui.update_state_mutex);
                        gui.app_has_update[target_path] = has_update;
                    }
                }
            }
            if (context_dialog == lang.deleting["delete_addcont"])
                fs::remove_all(ADDCONT_PATH);
            else if (context_dialog == lang.deleting["delete_license"])
                fs::remove_all(LICENSE_PATH);
            context_dialog.clear();
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::End();
    }

    // Information
    if (gui.vita_area.app_information) {
        ImGui::SetNextWindowPos(ImVec2(sdl::get_viewport().logical_x, sdl::get_viewport().logical_y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(display_size, ImGuiCond_Always);
        ImGui::Begin("##information", &gui.vita_area.app_information, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::SetWindowFontScale(1.5f * RES_SCALE.x);
        ImGui::SetCursorPos(ImVec2(10.0f * SCALE.x, 10.0f * SCALE.y));
        if (ImGui::Button("X", ImVec2(40.f * SCALE.x, 40.f * SCALE.y)) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle)) {
            gui.vita_area.app_information = false;
            gui.vita_area.information_bar = true;
        }
        if (const auto app_icon = get_app_icon(gui, app_path)) {
            ImGui::SetCursorPos(ImVec2((display_size.x / 2.f) - (INFO_ICON_SIZE.x / 2.f), 22.f * SCALE.x));
            const auto POS_MIN = ImGui::GetCursorScreenPos();
            const ImVec2 POS_MAX(POS_MIN.x + INFO_ICON_SIZE.x, POS_MIN.y + INFO_ICON_SIZE.y);
            ImGui::GetWindowDrawList()->AddImageRounded(*app_icon, POS_MIN, POS_MAX, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, INFO_ICON_SIZE.x * SCALE.x, ImDrawFlags_RoundCornersAll);
        }
        ImGui::SetCursorPos(ImVec2((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["name"] + "  ").c_str()).x, INFO_ICON_SIZE.y + (50.f * SCALE.y)));
        ImGui::TextColored(GUI_COLOR_TEXT, "%s ", lang.info["name"].c_str());
        ImGui::SameLine();
        ImGui::PushTextWrapPos(display_size.x - (85.f * SCALE.x));
        ImGui::TextColored(GUI_COLOR_TEXT, "%s", APP_INDEX->title.c_str());
        ImGui::PopTextWrapPos();
        if (!is_emulated_app && (title_id != "NPXS10007")) {
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["trophy_earning"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["trophy_earning"].c_str(), gui.app_selector.app_info.trophy.c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["parental_controls"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["parental_controls"].c_str(), APP_INDEX->parental_level == "0" ? "-" : fmt::format(fmt::runtime(lang.info["level"]), APP_INDEX->parental_level).c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["updated"] + "  ").c_str()).x);
            auto DATE_TIME = get_date_time(gui, emuenv, gui.app_selector.app_info.updated);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s %s", lang.info["updated"].c_str(), DATE_TIME[DateTime::DATE_MINI].c_str(), DATE_TIME[DateTime::CLOCK].c_str());
            if (is_12_hour_format) {
                ImGui::SameLine();
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", DATE_TIME[DateTime::DAY_MOMENT].c_str());
            }
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["size"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["size"].c_str(), get_unit_size(gui.app_selector.app_info.size) == "0 B" ? "-" : get_unit_size(gui.app_selector.app_info.size).c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["version"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["version"].c_str(), APP_INDEX->app_ver == "0.00" ? "-" : APP_INDEX->app_ver.c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["title_id"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["title_id"].c_str(), APP_INDEX->title_id.c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["category"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["category"].c_str(), (lang.info.contains(APP_INDEX->category) ? lang.info[APP_INDEX->category] : APP_INDEX->category).c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang_compat.name + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang_compat.name.c_str());
            ImGui::SameLine();
            ImGui::TextColored(compat_state_color, " %s", compat_state_str.c_str());
            ImGui::Spacing();
            ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["last_time_used"] + "  ").c_str()).x);
            ImGui::TextColored(GUI_COLOR_TEXT, "%s ", lang.info["last_time_used"].c_str());
            ImGui::SameLine();
            const auto user_app_times = app::get_user_app_times(emuenv);
            const auto time_app = user_app_times.find(app_path);
            if (time_app != user_app_times.end()) {
                tm date_tm = {};
                SAFE_LOCALTIME(&time_app->second.last_time_used, &date_tm);
                auto LAST_TIME = get_date_time(gui, emuenv, date_tm);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", LAST_TIME[DateTime::DATE_MINI].c_str(), LAST_TIME[DateTime::CLOCK].c_str());
                if (is_12_hour_format) {
                    ImGui::SameLine();
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", LAST_TIME[DateTime::DAY_MOMENT].c_str());
                }
                ImGui::Spacing();
                ImGui::SetCursorPosX((display_size.x / 2.f) - ImGui::CalcTextSize((lang.info["time_used"] + "  ").c_str()).x);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s  %s", lang.info["time_used"].c_str(), get_time_app_used(gui, time_app->second.time_used).c_str());
            } else
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang.info["never"].c_str());
        }
        ImGui::ScrollWhenDragging();
        ImGui::End();
    }
}

} // namespace gui

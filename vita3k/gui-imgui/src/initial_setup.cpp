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
#include <bgm_player/functions.h>
#include <config/config.h>
#include <config/functions.h>
#include <config/state.h>
#include <dialog/state.h>
#include <gui-imgui/functions.h>
#include <host/dialog/filesystem.h>
#include <regmgr/functions.h>
#include <util/syscon_nvs.h>

#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

namespace gui {

static bool syscon_versions_checked = false;
static bool syscon_os0_valid = false;
static bool syscon_sysdata_valid = false;

#ifdef __ANDROID__
namespace {

bool has_android_storage_access(JNIEnv *env, jobject activity) {
    if (!env || !activity)
        return false;

    jclass version = env->FindClass("android/os/Build$VERSION");
    jfieldID sdk_int = version ? env->GetStaticFieldID(version, "SDK_INT", "I") : nullptr;
    if (!sdk_int) {
        LOG_ERROR("Could not read Android SDK version");
        if (env->ExceptionCheck())
            env->ExceptionClear();
        if (version)
            env->DeleteLocalRef(version);
        return false;
    }
    const jint sdk_version = env->GetStaticIntField(version, sdk_int);
    env->DeleteLocalRef(version);
    if (sdk_version < 30)
        return true;

    jclass storage = env->FindClass("org/vita3k/emulator/StorageAccess");
    jmethodID method = storage ? env->GetStaticMethodID(storage, "hasStorageAccess", "(Landroid/content/Context;)Z") : nullptr;
    const jboolean result = method ? env->CallStaticBooleanMethod(storage, method, activity) : JNI_FALSE;
    const bool failed = env->ExceptionCheck();
    if (failed) {
        LOG_ERROR("Android StorageAccess.hasStorageAccess failed");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (storage)
        env->DeleteLocalRef(storage);
    return !failed && result == JNI_TRUE;
}

void request_android_storage_access(JNIEnv *env, jobject activity) {
    if (!env || !activity)
        return;

    jclass storage = env->FindClass("org/vita3k/emulator/StorageAccess");
    jmethodID create_intent = storage ? env->GetStaticMethodID(storage, "createManageAllFilesIntent", "(Landroid/content/Context;)Landroid/content/Intent;") : nullptr;
    jobject intent = create_intent ? env->CallStaticObjectMethod(storage, create_intent, activity) : nullptr;
    jclass activity_class = intent ? env->GetObjectClass(activity) : nullptr;
    jmethodID start_activity = activity_class ? env->GetMethodID(activity_class, "startActivity", "(Landroid/content/Intent;)V") : nullptr;
    if (start_activity)
        env->CallVoidMethod(activity, start_activity, intent);
    if (env->ExceptionCheck()) {
        LOG_ERROR("Android storage permission request failed");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (activity_class)
        env->DeleteLocalRef(activity_class);
    if (intent)
        env->DeleteLocalRef(intent);
    if (storage)
        env->DeleteLocalRef(storage);
}

} // namespace
#endif

void invalidate_initial_setup_syscon_cache() {
    syscon_versions_checked = false;
}

void get_firmware_file(EmuEnvState &emuenv) {
    const std::map<int, std::string> locale_id = {
        { SCE_SYSTEM_PARAM_LANG_JAPANESE, "ja-jp" },
        { SCE_SYSTEM_PARAM_LANG_ENGLISH_US, "en-us" },
        { SCE_SYSTEM_PARAM_LANG_FRENCH, "fr-fr" },
        { SCE_SYSTEM_PARAM_LANG_SPANISH, "es-es" },
        { SCE_SYSTEM_PARAM_LANG_GERMAN, "de-de" },
        { SCE_SYSTEM_PARAM_LANG_ITALIAN, "it-it" },
        { SCE_SYSTEM_PARAM_LANG_DUTCH, "nl-nl" },
        { SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT, "pt-pt" },
        { SCE_SYSTEM_PARAM_LANG_RUSSIAN, "ru-ru" },
        { SCE_SYSTEM_PARAM_LANG_KOREAN, "ko-kr" },
        { SCE_SYSTEM_PARAM_LANG_CHINESE_T, "zh-hant-hk" },
        { SCE_SYSTEM_PARAM_LANG_CHINESE_S, "zh-hans-cn" },
        { SCE_SYSTEM_PARAM_LANG_FINNISH, "fi-fi" },
        { SCE_SYSTEM_PARAM_LANG_SWEDISH, "sv-se" },
        { SCE_SYSTEM_PARAM_LANG_DANISH, "da-dk" },
        { SCE_SYSTEM_PARAM_LANG_NORWEGIAN, "no-no" },
        { SCE_SYSTEM_PARAM_LANG_POLISH, "pl-pl" },
        { SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR, "pt-br" },
        { SCE_SYSTEM_PARAM_LANG_ENGLISH_GB, "en-gb" },
        { SCE_SYSTEM_PARAM_LANG_TURKISH, "tr-tr" },
    };
    const auto &locale = locale_id.at(emuenv.cfg.sys_lang);
    open_path(fmt::format("https://www.playstation.com/{}/support/hardware/psvita/system-software", locale));
}

void draw_initial_setup(GuiState &gui, EmuEnvState &emuenv) {
    enum InitialSetup {
        SELECT_CONSOLE_REGION,
        SELECT_LANGUAGE,
        SELECT_PREF_PATH,
        INSTALL_FIRMWARE,
        SELECT_INTERFACE_SETTINGS,
        FINISHED
    };

#ifdef __ANDROID__
    static bool has_all_files_access = false;
#endif
    static InitialSetup setup = SELECT_CONSOLE_REGION;
    static std::string title_str;

    const auto &viewport = sdl::get_viewport();
    const ImVec2 VIEWPORT_SIZE(viewport.logical_width, viewport.logical_height);
    const ImVec2 VIEWPORT_POS(viewport.logical_x, viewport.logical_y);
    const ImVec2 RES_SCALE(viewport.scale_x, viewport.scale_y);
    const auto SCALE = ImVec2(RES_SCALE.x * viewport.manual_dpi_scale, RES_SCALE.y * viewport.manual_dpi_scale);
    const ImVec2 WINDOW_SIZE(756.f * SCALE.x, 418.f * SCALE.y);
    const auto SELECT_SIZE(72.f * SCALE.y);
    const ImVec2 BUTTON_SIZE(186.f * SCALE.x, 52.f * SCALE.y);
    const ImVec2 BUTTON_POS(8.f * SCALE.x, VIEWPORT_SIZE.y - BUTTON_SIZE.y - (6.f * SCALE.y));
    const ImVec2 BIG_BUTTON_SIZE(364.f * SCALE.x, 48.f * SCALE.y);
    const ImVec2 BIG_BUTTON_POS((WINDOW_SIZE.x / 2.f) - (BIG_BUTTON_SIZE.x / 2.f), WINDOW_SIZE.y - BIG_BUTTON_SIZE.y - (20.f * SCALE.y));

    auto &lang = gui.lang.initial_setup;
    auto &welcome = gui.lang.welcome;

    const auto is_default_path = emuenv.vita_fs_path == emuenv.default_path;
    const auto FW_PREINST_PATH{ emuenv.vita_fs_path / "pd0" };
    const auto FW_PREINST_INSTALLED = fs::exists(FW_PREINST_PATH) && !fs::is_empty(FW_PREINST_PATH);
    const auto FW_PATH{ emuenv.vita_fs_path / "vs0" };
    const auto FW_INSTALLED = fs::exists(FW_PATH) && !fs::is_empty(FW_PATH);
    const auto FW_FONT_PATH{ emuenv.vita_fs_path / "sa0" };
    const auto FW_FONT_INSTALLED = fs::exists(FW_FONT_PATH) && !fs::is_empty(FW_FONT_PATH);
    ImGui::PushFont(gui.vita_font[gui.current_font_level]);
    ImGui::SetNextWindowPos(VIEWPORT_POS, ImGuiCond_Always);
    ImGui::SetNextWindowSize(VIEWPORT_SIZE, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::Begin("##initial_setup", &emuenv.cfg.initialize, ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);

    ImGui::GetBackgroundDrawList()->AddRectFilled(VIEWPORT_POS, ImVec2(VIEWPORT_POS.x + VIEWPORT_SIZE.x, VIEWPORT_POS.y + VIEWPORT_SIZE.y), IM_COL32(194.f, 207.f, 241.f, 255.f), 0.f, ImDrawFlags_RoundCornersAll);
    ImGui::SetNextWindowPos(ImVec2(VIEWPORT_POS.x + (98.f * SCALE.x), VIEWPORT_POS.y + (30 * SCALE.y)), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 12.f * SCALE.x);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.f * SCALE.x);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 2.f * SCALE.x);
    ImGui::PushStyleColor(ImGuiCol_Border, GUI_COLOR_TEXT);
    ImGui::SetNextWindowBgAlpha(0.0f);

    ImGui::BeginChild("##window_box", WINDOW_SIZE, ImGuiChildFlags_Borders, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::SetWindowFontScale(1.6f * RES_SCALE.x);
    const auto SELECT_COLOR = ImVec4(0.23f, 0.68f, 0.95f, 0.60f);
    const auto SELECT_COLOR_HOVERED = ImVec4(0.23f, 0.68f, 0.99f, 0.80f);
    const auto SELECT_COLOR_ACTIVE = ImVec4(0.23f, 0.68f, 1.f, 1.f);

    ImGui::SetCursorPosY((47 * SCALE.y) - (ImGui::GetFontSize() / 2.f));
    TextCentered(title_str.c_str());
    ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
    ImGui::SetCursorPosY(94.f * SCALE.y);
    ImGui::Separator();
    switch (setup) {
    case SELECT_CONSOLE_REGION: {
        title_str = "Console Region";
        ImGui::SetNextWindowPos(ImVec2(VIEWPORT_POS.x + (108.f * SCALE.x), VIEWPORT_POS.y + (126.f * SCALE.y)), ImGuiCond_Always);
        ImGui::BeginChild("##console_region_list", ImVec2(WINDOW_SIZE.x - (70.f * SCALE.x), WINDOW_SIZE.y - (108.f * SCALE.y)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Columns(3, nullptr, false);
        ImGui::SetColumnWidth(0, 0.f);
        ImGui::SetColumnWidth(1, 32.f * SCALE.x);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_Header, SELECT_COLOR);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, SELECT_COLOR_HOVERED);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, SELECT_COLOR_ACTIVE);
        for (const auto &option : console_region_options) {
            ImGui::PushID(static_cast<int>(option.region));
            ImGui::NextColumn();
            const bool is_current_region = emuenv.cfg.console_region == static_cast<int>(option.region);
            const char *label = option.label;
            if (ImGui::Selectable(is_current_region ? "V" : "##console_region_list", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(WINDOW_SIZE.x, SELECT_SIZE)))
                emuenv.cfg.console_region = static_cast<int>(option.region);
            ImGui::NextColumn();
            ImGui::Selectable(label, false, ImGuiSelectableFlags_None, ImVec2(WINDOW_SIZE.x, SELECT_SIZE));
            ImGui::Separator();
            ImGui::NextColumn();
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
        ImGui::Columns(1);
        ImGui::ScrollWhenDragging();
        ImGui::EndChild();
        break;
    }
    case SELECT_LANGUAGE:
        title_str = lang["select_language"];
        ImGui::SetNextWindowPos(ImVec2(VIEWPORT_POS.x + (198.f * SCALE.x), VIEWPORT_POS.y + (126.f * SCALE.y)), ImGuiCond_Always);
        ImGui::BeginChild("##lang_list", ImVec2(WINDOW_SIZE.x - (200.f * SCALE.x), WINDOW_SIZE.y - (108.f * SCALE.y)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Columns(3, nullptr, false);
        ImGui::SetColumnWidth(0, 90.f * SCALE.x);
        ImGui::SetColumnWidth(1, 34.f * SCALE.x);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_Header, SELECT_COLOR);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, SELECT_COLOR_HOVERED);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, SELECT_COLOR_ACTIVE);
        for (const auto &sys_lang : LIST_SYS_LANG) {
            ImGui::PushID(sys_lang.first);
            // Empty Padding
            ImGui::NextColumn();
            const auto is_current_lang = emuenv.cfg.sys_lang == sys_lang.first;
            if (ImGui::Selectable(is_current_lang ? "V" : "##lang_list", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(WINDOW_SIZE.x, SELECT_SIZE))) {
                emuenv.cfg.sys_lang = sys_lang.first;
                gui::init_lang(gui.lang, emuenv);
            }
            ImGui::NextColumn();
            ImGui::Selectable(sys_lang.second.c_str(), false, ImGuiSelectableFlags_None, ImVec2(WINDOW_SIZE.x, SELECT_SIZE));
            ImGui::Separator();
            ImGui::NextColumn();
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
        ImGui::Columns(1);
        ImGui::ScrollWhenDragging();
        ImGui::EndChild();
        break;

    case SELECT_PREF_PATH:
        title_str = lang["select_pref_path"];
        ImGui::SetCursorPosY((WINDOW_SIZE.y / 2.f) - ImGui::GetFontSize());
#ifdef __ANDROID__
        has_all_files_access = []() -> bool {
            JNIEnv *env = reinterpret_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
            jobject activity = reinterpret_cast<jobject>(SDL_GetAndroidActivity());
            const bool has_access = has_android_storage_access(env, activity);
            if (env && activity)
                env->DeleteLocalRef(activity);
            return has_access;
        }();

        if (!has_all_files_access) {
            TextColoredCentered(ImVec4(0.98f, 0.01f, 0.20f, 1.0f), lang["storage_file_permissions"].c_str(), 20.f * SCALE.x);
            ImGui::SetCursorPos(BIG_BUTTON_POS);
            if (ImGui::Button(lang["grant_access"].c_str(), BIG_BUTTON_SIZE)) {
                JNIEnv *env = reinterpret_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
                jobject activity = reinterpret_cast<jobject>(SDL_GetAndroidActivity());
                request_android_storage_access(env, activity);
                if (env && activity)
                    env->DeleteLocalRef(activity);
            }
            break;
        }
#endif
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang["current_emu_path"].c_str());
        ImGui::Spacing();
        TextCentered(fs_utils::path_to_utf8(emuenv.vita_fs_path).c_str(), 0);
        ImGui::SetCursorPos(!is_default_path ? ImVec2((WINDOW_SIZE.x / 2.f) - BIG_BUTTON_SIZE.x - (20.f * SCALE.x), BIG_BUTTON_POS.y) : BIG_BUTTON_POS);
        if (ImGui::Button(lang["change_emu_path"].c_str(), BIG_BUTTON_SIZE)) {
            fs::path emulator_path{};
            host::dialog::filesystem::Result result = host::dialog::filesystem::pick_folder(emulator_path);

            if ((result == host::dialog::filesystem::Result::SUCCESS) && (emulator_path.native() != emuenv.vita_fs_path.native())) {
                app::switch_emulator_path(emuenv, emulator_path);
            } else if (result == host::dialog::filesystem::Result::ERROR) {
                LOG_CRITICAL("Error initializing file dialog: {}", host::dialog::filesystem::get_error());
            }
        }
        if (!is_default_path) {
            ImGui::SameLine(0, 40.f * SCALE.x);
            if (ImGui::Button(lang["reset_emu_path"].c_str(), BIG_BUTTON_SIZE)) {
                if (emuenv.default_path != emuenv.vita_fs_path) {
                    app::switch_emulator_path(emuenv, emuenv.default_path);
                }
            }
        }
        break;

    case INSTALL_FIRMWARE: {
        if (!syscon_versions_checked && (FW_INSTALLED || FW_FONT_INSTALLED)) {
            uint32_t os0_sw_version{};
            syscon_os0_valid = static_cast<bool>(syscon_nvs::read_os0_sw_version(emuenv.vita_fs_path, os0_sw_version));
            uint32_t sysdata_version{};
            syscon_sysdata_valid = static_cast<bool>(syscon_nvs::read_sysdata_version(emuenv.vita_fs_path, sysdata_version));
            syscon_versions_checked = true;
        }

        title_str = lang["install_firmware"];
        ImGui::SetCursorPosY((WINDOW_SIZE.y / 2.f) - (ImGui::GetFontSize() * 3.5f));
        TextColoredCentered(GUI_COLOR_TEXT_TITLE, lang["install_highly_recommended"].c_str());
        ImGui::Spacing();
        if (ImGui::Button(welcome["download_preinst_firmware"].c_str(), BIG_BUTTON_SIZE))
            open_path("https://bit.ly/4hlePsX");
        ImGui::SameLine(0, 20.f * SCALE.x);
        ImGui::Text("%s %s", lang["installed"].c_str(), FW_PREINST_INSTALLED ? "V" : "X");
        ImGui::Spacing();
        if (ImGui::Button(welcome["download_firmware"].c_str(), BIG_BUTTON_SIZE))
            get_firmware_file(emuenv);
        ImGui::SameLine(0, 20.f * SCALE.x);
        if (FW_INSTALLED && syscon_versions_checked && !syscon_os0_valid)
            ImGui::TextColored(ImVec4(1.f, 0.35f, 0.1f, 1.f), "%s", lang["reinstall_required"].c_str());
        else
            ImGui::Text("%s %s", lang["installed"].c_str(), FW_INSTALLED ? "V" : "X");
        ImGui::Spacing();
        if (ImGui::Button(lang["download_sys_firmware"].c_str(), BIG_BUTTON_SIZE))
            open_path("https://bit.ly/48ouDaa");
        ImGui::SameLine(0, 20.f * SCALE.x);
        if (FW_FONT_INSTALLED && syscon_versions_checked && !syscon_sysdata_valid)
            ImGui::TextColored(ImVec4(1.f, 0.35f, 0.1f, 1.f), "%s", lang["reinstall_required"].c_str());
        else
            ImGui::Text("%s %s", lang["installed"].c_str(), FW_FONT_INSTALLED ? "V" : "X");
        ImGui::SetCursorPos(BIG_BUTTON_POS);
        if (ImGui::Button(lang["install_firmware_file"].c_str(), BIG_BUTTON_SIZE))
            gui.file_menu.firmware_install_dialog = true;
        if (gui.file_menu.firmware_install_dialog) {
            ImGui::SetWindowFontScale(RES_SCALE.y);
            draw_firmware_install_dialog(gui, emuenv);
        }
        break;
    }

    case SELECT_INTERFACE_SETTINGS:
        title_str = lang["select_interface_settings"];
        ImGui::SetCursorPosY((WINDOW_SIZE.y / 2.f) - (ImGui::GetFontSize() * 3.f));
        ImGui::Checkbox(gui.lang.settings_dialog.gui["display_info_message"].c_str(), &emuenv.cfg.display_info_message);
        SetTooltipEx(gui.lang.settings_dialog.gui["display_info_message_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(gui.lang.settings_dialog.gui["display_system_apps"].c_str(), &emuenv.cfg.display_system_apps);
        SetTooltipEx(gui.lang.settings_dialog.gui["display_system_apps_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang["show_info_bar"].c_str(), &emuenv.cfg.show_info_bar);
        SetTooltipEx(lang["info_bar_description"].c_str());
        ImGui::SameLine();
        ImGui::Checkbox(lang["show_live_area_screen"].c_str(), &emuenv.cfg.show_live_area_screen);
        SetTooltipEx(lang["live_area_screen_description"].c_str());
        ImGui::Spacing();
        ImGui::Checkbox(lang["apps_list_grid"].c_str(), &emuenv.cfg.apps_list_grid);
        SetTooltipEx(lang["apps_list_grid_description"].c_str());
        if (!emuenv.cfg.apps_list_grid) {
            ImGui::Spacing();
            ImGui::SliderInt(lang["icon_size"].c_str(), &emuenv.cfg.icon_size, 64, 128);
            SetTooltipEx(lang["select_icon_size"].c_str());
        }
        ImGui::Spacing();
        if (ImGui::Checkbox(gui.lang.settings.sound_display["system_music"].c_str(), &emuenv.cfg.system_music.value()))
            bgm_player::switch_bgm_state(!emuenv.cfg.system_music.value());
        SetTooltipEx("This option can be changed later in the system Settings app.");
        if (emuenv.cfg.system_music.value()) {
            ImGui::Spacing();
            if (ImGui::SliderInt(gui.lang.settings_dialog.audio["bgm_volume"].c_str(), &emuenv.cfg.bgm_volume, 0, 100, "%d %%", ImGuiSliderFlags_AlwaysClamp))
                bgm_player::set_bgm_volume(emuenv.cfg.bgm_volume);
            SetTooltipEx(gui.lang.settings_dialog.audio["bgm_volume_description"].c_str());
        }
        break;

    case FINISHED:
        title_str = lang["completed"];
        ImGui::SetCursorPosY((WINDOW_SIZE.y / 2.f) - ImGui::GetFontSize());
        TextCentered(lang["completed_setup"].c_str());
        ImGui::SetCursorPos(BIG_BUTTON_POS);
        if (ImGui::Button(::lang::get(::lang::str::ok).c_str(), BIG_BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_cross)) {
            if (FW_INSTALLED) {
                const int region_no = console_region_number(emuenv.cfg.console_region);
                if (region_no < 0) {
                    LOG_ERROR("Cannot update /REGISTRY/region_no for invalid console region {}.", emuenv.cfg.console_region);
                } else if (const SceInt32 registry_error = regmgr::get_key_type_error(emuenv.regmgr, "/REGISTRY", "region_no", REG_TYPE_INT); registry_error < 0) {
                    LOG_WARN("Cannot apply console region because /REGISTRY/region_no is not ready: 0x{:08X}.", static_cast<uint32_t>(registry_error));
                } else if (const SceInt32 error = regmgr::set_region_no(emuenv.regmgr, region_no); error < 0) {
                    LOG_ERROR("Cannot update /REGISTRY/region_no to {}: 0x{:08X}.", region_no, static_cast<uint32_t>(error));
                }
            }
            emuenv.cfg.initialize = true;
            bgm_player::stop_bgm();
            config::serialize_config(emuenv.cfg, emuenv.config_path);
        }
        break;
    default:
        LOG_ERROR("Unknown initial setup step: {}", static_cast<int>(setup));
        break;
    }

    ImGui::SetWindowFontScale(1.f);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(1.5f * RES_SCALE.x);

    // Draw Button
    ImGui::SetCursorPos(BUTTON_POS);
    if ((setup > SELECT_CONSOLE_REGION) && ImGui::Button(lang["back"].c_str(), BUTTON_SIZE) || (setup > SELECT_CONSOLE_REGION) && ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle))
        setup = (InitialSetup)(setup - 1);
    ImGui::SetCursorPos(ImVec2(VIEWPORT_SIZE.x - BUTTON_SIZE.x - BUTTON_POS.x, BUTTON_POS.y));
#ifdef __ANDROID__
    ImGui::BeginDisabled((setup == SELECT_PREF_PATH) && !has_all_files_access);
#endif
    if ((setup < FINISHED) && (ImGui::Button(lang["next"].c_str(), BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_cross))) {
        setup = (InitialSetup)(setup + 1);
        config::serialize_config(emuenv.cfg, emuenv.config_path);
    }
#ifdef __ANDROID__
    ImGui::EndDisabled();
#endif
    ImGui::SetWindowFontScale(1.f);

    ImGui::PopStyleVar();
    ImGui::End();
    ImGui::PopFont();
}

} // namespace gui

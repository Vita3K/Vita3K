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

#include "archive.h"
#include "interface.h"

#include <app/functions.h>
#include <app/session_controller.h>
#include <config/functions.h>
#include <config/version.h>
#include <emuenv/state.h>
#include <gdbstub/functions.h>
#include <gdbstub/state.h>
#include <gui-qt/gui_language.h>
#include <gui-qt/gui_settings.h>
#include <gui-qt/log_widget.h>
#include <gui-qt/main_window.h>
#include <gui-qt/persistent_settings.h>
#include <io/state.h>
#include <modules/module_parent.h>
#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <packages/sfo.h>
#include <sdl-frontend/session.h>
#include <shader/spirv_recompiler.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <util/sysinfo.h>

#include <QApplication>
#include <QMessageBox>
#include <QSysInfo>

#if USE_DISCORD
#include <app/discord.h>
#endif

#ifdef _WIN32
#include <combaseapi.h>
#define SDL_MAIN_HANDLED
#endif

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#endif

#include "gui-qt/qt_utils.h"

#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_main.h>

#include <cstdlib>
#include <optional>

int main(int argc, char *argv[]) {
#ifdef __APPLE__
    qputenv("QT_MTL_NO_TRANSACTION", "1");
    qputenv("QT_MAC_NO_CONTAINER_LAYER", "1");
#endif

    QCoreApplication::setOrganizationName(QStringLiteral("Vita3K"));
    QCoreApplication::setApplicationName(QStringLiteral("Vita3K"));

#ifdef TRACY_ENABLE
    ZoneScoped; // Tracy - Track main function scope
#endif

    Root root_paths;
    bool portable = app::init_paths(root_paths);

    if (!fs::exists(root_paths.get_vita_fs_path())) {
        fs::create_directories(root_paths.get_vita_fs_path());
    }

    LogWidget::register_callback();
    if (logging::init(root_paths, true) != Success) {
        return InitConfigFailed;
    }

    // Check admin privs before init starts to avoid creating of file as other user by accident
    bool admin_priv = false;
#ifdef _WIN32
    // https://stackoverflow.com/questions/8046097/how-to-check-if-a-process-has-the-administrative-rights
    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION Elevation;
        DWORD cbSize = sizeof(TOKEN_ELEVATION);
        if (GetTokenInformation(hToken, TokenElevation, &Elevation, sizeof(Elevation), &cbSize)) {
            admin_priv = Elevation.TokenIsElevated;
        }
    }
    if (hToken) {
        CloseHandle(hToken);
    }
#else
    auto uid = getuid();
    auto euid = geteuid();

    // if either effective uid or uid is the one of the root user assume running as root.
    // else if euid and uid are different then permissions errors can happen if its running
    // as a completely different user than the uid/euid
    if (uid == 0 || euid == 0 || uid != euid)
        admin_priv = true;
#endif

    Config cfg{};
    EmuEnvState emuenv;
    const auto config_err = config::init_config(cfg, argc, argv, root_paths, portable);

    if (config_err != Success) {
        if (config_err == QuitRequested) {
            if (cfg.recompile_shader_path.has_value()) {
                LOG_INFO("Recompiling {}", *cfg.recompile_shader_path);
                shader::convert_gxp_to_glsl_from_filepath(*cfg.recompile_shader_path);
            }
            if (cfg.delete_title_id.has_value()) {
                const auto app_path{ *cfg.delete_title_id };
                emuenv.vita_fs_path = cfg.get_vita_fs_path();
                emuenv.config_path = root_paths.get_config_path();
                emuenv.log_path = root_paths.get_log_path();
                emuenv.cache_path = root_paths.get_cache_path();
                emuenv.shared_path = root_paths.get_shared_path();
                emuenv.cfg.sys_lang = cfg.sys_lang;
                emuenv.io.user_id = "00";
                if (!app::init_apps_list(emuenv)) {
                    LOG_ERROR("Failed to load installed apps; refusing to delete '{}'.", app_path);
                    return InitConfigFailed;
                }
                app::delete_app(emuenv, app_path);
            }
            if (cfg.pup_path.has_value()) {
                fs::create_directories(cfg.get_vita_fs_path());
                LOG_INFO("Installing firmware file {}", *cfg.pup_path);
                install_pup(cfg.get_vita_fs_path(), *cfg.pup_path, [](uint32_t progress) {
                    LOG_INFO("Firmware installation progress: {}%", progress);
                });
            }
            if (cfg.pkg_path.has_value() && cfg.pkg_zrif.has_value()) {
                fs::create_directories(cfg.get_vita_fs_path());
                LOG_INFO("Installing pkg from {} ", *cfg.pkg_path);
                emuenv.cache_path = root_paths.get_cache_path();
                emuenv.vita_fs_path = cfg.get_vita_fs_path();
                auto pkg_path = fs_utils::utf8_to_path(*cfg.pkg_path);
                install_pkg(pkg_path, emuenv, *cfg.pkg_zrif, [](float) {});
            }
            return Success;
        }
        LOG_ERROR("Failed to initialise config");
        return InitConfigFailed;
    }

    // The SDL frontend runs without Qt, so it needs no display server
    std::optional<QApplication> qt_app;
    if (cfg.frontend == Frontend::qt) {
        qt_app.emplace(argc, argv);
        gui::i18n::apply_ui_language(*qt_app, cfg.user_lang, emuenv.static_assets_path);
    }

    std::error_code vita_fs_err;
    fs::create_directories(cfg.get_vita_fs_path(), vita_fs_err);
    if (vita_fs_err) {
        LOG_ERROR("Cannot create the VitaFS folder {}: {}", cfg.get_vita_fs_path(), vita_fs_err.message());
        if (qt_app)
            QMessageBox::critical(nullptr, "Error",
                QString("Cannot create the emulator storage folder:\n%1\n\n%2\n\nSet pref-path in config.yml to a folder you can write to, or remove that line to use the default folder.")
                    .arg(gui::utils::to_qt_path(cfg.get_vita_fs_path()), QString::fromStdString(vita_fs_err.message())));
        return InitConfigFailed;
    }

#ifdef _WIN32
    {
        auto res = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        LOG_ERROR_IF(res == S_FALSE, "Failed to initialize COM Library");
    }
#endif

    if (cfg.console) {
        if (logging::init(root_paths, false) != Success)
            return InitConfigFailed;
    } else {
        // Joystick events on background thread
        SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
        // Enable HIDAPI rumble for DS4/DS
        SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
        // Enable Switch controller
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "1");

        // The SDL frontend initializes SDL for each session itself
        if (qt_app) {
            std::atexit(SDL_Quit);
            if (!SDL_Init(SDL_INIT_AUDIO | SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC | SDL_INIT_SENSOR)) {
                LOG_ERROR("SDL initialisation failed: {}", SDL_GetError());
                QMessageBox::critical(nullptr, "Error", "SDL initialisation failed.");
                return SDLInitFailed;
            }
            if (!SDL_InitSubSystem(SDL_INIT_CAMERA))
                LOG_WARN("SDL camera initialisation failed, continuing without it: {}", SDL_GetError());
        }
    }

    LOG_INFO("{}", window_title);
    LOG_INFO("OS: {}", QSysInfo::prettyProductName().toStdString());
    LOG_INFO("CPU: {}", util::get_system_info());
    LOG_INFO("Available ram memory: {} MiB", SDL_GetSystemRAM());

    app::AppRunType run_type = app::AppRunType::Unknown;
    if (cfg.run_app_path)
        run_type = app::AppRunType::Extracted;

    if (!app::init(emuenv, cfg, root_paths)) {
        LOG_ERROR("Emulated environment initialization failed.");
        if (qt_app)
            QMessageBox::critical(nullptr, "Error", "Emulated environment initialization failed.");
        return 1;
    }

    init_libraries(emuenv);

    if (!app::init_apps_list(emuenv)) {
        LOG_ERROR("Failed to initialize apps list.");
        return 1;
    }

    app::load_users(emuenv);

    if (emuenv.cfg.content_path.has_value()) {
        const auto extension = string_utils::tolower(emuenv.cfg.content_path->extension().string());
        const auto is_archive = (extension == ".vpk") || (extension == ".zip");
        const auto is_rif = (extension == ".rif") || (emuenv.cfg.content_path->filename() == "work.bin");
        const auto is_directory = fs::is_directory(*emuenv.cfg.content_path);

        std::string boot_title_id;

        if (is_archive) {
            LOG_INFO("Installing archive from CLI: {}", emuenv.cfg.content_path->string());
            std::vector<ContentInfo> contents_info = install_archive(emuenv, *emuenv.cfg.content_path);
            const auto content_index = std::ranges::find_if(contents_info, [](const ContentInfo &c) {
                return c.category == "gd";
            });
            if (content_index != contents_info.end() && content_index->state)
                boot_title_id = content_index->title_id;
        } else if (is_directory) {
            LOG_INFO("Installing contents from CLI: {}", emuenv.cfg.content_path->string());
            if (install_contents(emuenv, *emuenv.cfg.content_path) == 1 && emuenv.app_info.app_category == "gd")
                boot_title_id = emuenv.app_info.app_title_id;
        } else if (is_rif) {
            LOG_INFO("Installing license from CLI: {}", emuenv.cfg.content_path->string());
            copy_license(emuenv, *emuenv.cfg.content_path);
        } else {
            LOG_ERROR("File: [{}] is not a supported content type.", emuenv.cfg.content_path->string());
        }

        emuenv.cfg.content_path.reset();

        if (!boot_title_id.empty()) {
            emuenv.cfg.run_app_path = boot_title_id;
            LOG_INFO("Content installed, will auto-boot: {}", boot_title_id);
        }

        if (!app::init_apps_list(emuenv)) {
            LOG_ERROR("Failed to refresh apps list after content install.");
        }
    }

    if (emuenv.cfg.frontend == Frontend::sdl) {
        if (!emuenv.cfg.run_app_path) {
            LOG_ERROR("The SDL frontend needs an installed app to run, given with -r");
            return 1;
        }
        app::AppSessionController session(emuenv);

        const sdl_frontend::Hooks hooks{
            .on_guide_button = [&] {
                const bool is_paused = session.is_paused();
                session.set_pause_reason(app::AppSessionPauseReason::User, !is_paused);
            },
        };

        const int exit_code = sdl_frontend::run(emuenv, session, AppLaunchRequest{ .app_path = *emuenv.cfg.run_app_path }, hooks);
        // Before the paths a client's request can still read go away
        if (emuenv.gdb.server_thread)
            server_close(emuenv);
#ifdef _WIN32
        CoUninitialize();
#endif
        return exit_code;
    }

    const QString gui_configs_dir = gui::utils::to_qt_path(emuenv.config_path / "gui-configs");
    auto gui_settings = std::make_shared<GuiSettings>(gui_configs_dir, emuenv.static_assets_path / "data" / "gui-configs" / "custom-themes");
    auto persistent_settings = std::make_shared<PersistentSettings>(gui_configs_dir);

    MainWindow mainwindow(emuenv, gui_settings, persistent_settings, admin_priv);

    mainwindow.show();
    if (mainwindow.prompt_startup_warnings())
        qt_app->exec();

    // Process exit: per-session teardown intentionally leaves the gdbstub
    // thread alive across LoadExec/relaunch so a client can stay attached.
    // The thread lives in emuenv.gdb.server_thread and is still joinable at
    // this point; letting EmuEnvState destruct without joining it would
    // invoke ~std::thread on a joinable thread, which calls std::terminate
    // (CRT fast-fail 0xC0000409).
    if (emuenv.gdb.server_thread)
        server_close(emuenv);

#ifdef _WIN32
    CoUninitialize();
#endif

    return Success;
}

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

#include <sdl-frontend/main_window.h>

#include <app/functions.h>
#include <app/session_controller.h>
#if USE_DISCORD
#include <app/discord.h>
#endif
#include <config/state.h>
#include <config/version.h>
#include <display/state.h>
#include <emuenv/app_launch_request.h>
#include <emuenv/state.h>
#include <io/state.h>
#include <renderer/state.h>
#include <sdl-frontend/app_selector.h>
#include <sdl-frontend/functions.h>
#include <sdl/functions.h>
#include <util/exit_code.h>
#include <util/log.h>

#include <SDL3/SDL.h>

namespace sdl_frontend {

void MainWindow::destroy(EmuEnvState &emuenv) {
    destroy_app_selector(emuenv.window.get());
    emuenv.window.reset();
}

bool MainWindow::initialize(EmuEnvState &emuenv) {
    if (emuenv.window) {
        LOG_ERROR("Cannot initialize the SDL frontend while a window already exists.");
        return false;
    }
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef __ANDROID__
    flags |= SDL_WINDOW_FULLSCREEN;
#else
    if (emuenv.cfg.fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN;
    }
#endif

    auto *sdl_window = sdl::create_window(window_title, emuenv.backend_renderer, flags);
    if (!sdl_window) {
        LOG_ERROR("SDL window creation failed: {}", SDL_GetError());
        return false;
    }
    emuenv.window = WindowPtr(sdl_window, SDL_DestroyWindow);
    if (!sdl::update_viewport(sdl_window, emuenv.cfg.current_config.stretch_the_display_area,
            emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect, sdl::is_window_fullscreen(sdl_window))) {
        emuenv.window.reset();
        return false;
    }
    return true;
}

FrontendState &MainWindow::frontend_state() {
    return state;
}

static int run_frontend_loop(EmuEnvState &emuenv, MainWindow &main_window) {
    auto *window = emuenv.window.get();
    auto &frontend_state = main_window.frontend_state();

    app::AppSessionController session(emuenv);
    Hooks hooks{};
    hooks.on_guide_button = [&session] {
        const bool is_paused = session.is_paused();
        session.set_pause_reason(app::AppSessionPauseReason::User, !is_paused);
    };
#if USE_DISCORD
    bool discord_rich_presence_old = false;
    bool discord_presence_initialized = false;
    std::string discord_presence_state;
    std::string discord_presence_details;
    std::int32_t discord_presence_process_id = 0;
    const auto sync_discord = [&]() {
        const bool just_connected = discordrpc::update_init_status(emuenv.cfg.discord_rich_presence, &discord_rich_presence_old);
        if (!emuenv.cfg.discord_rich_presence || !discordrpc::is_running()) {
            discord_presence_initialized = false;
            return;
        }

        std::string state;
        std::string details = "Idle";
        std::int32_t process_id = 0;
        if (session.has_active_session()) {
            const auto app_identity = app::get_running_app_identity(emuenv);
            state = app_identity.title_id;
            details = app_identity.title_name;
            process_id = app_identity.process_id;
        }

        if (just_connected || !discord_presence_initialized || state != discord_presence_state
            || details != discord_presence_details || process_id != discord_presence_process_id) {
            discordrpc::update_presence(state, details);
            discord_presence_state = std::move(state);
            discord_presence_details = std::move(details);
            discord_presence_process_id = process_id;
            discord_presence_initialized = true;
        }
    };
    hooks.on_update = sync_discord;
#endif

    if (emuenv.cfg.run_app_path) {
        const auto result = run(emuenv, session, *window,
            AppLaunchRequest{ .app_path = *emuenv.cfg.run_app_path, .self_path = emuenv.cfg.self_path }, hooks);
        if (result.window_closed || result.app_exited || result.exit_code != Success)
            return result.exit_code;
        sdl::update_viewport(window, emuenv.cfg.current_config.stretch_the_display_area,
            emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect, sdl::is_window_fullscreen(window));
    }
    if (!emuenv.cfg.initial_setup && !emuenv.cfg.run_app_path) {
        if (!run_initial_setup(emuenv, window))
            return SDLInitFailed;
    }
    if (!initialize_app_selector(emuenv, window))
        return SDLInitFailed;

    bool running = true;
    while (running) {
#if USE_DISCORD
        sync_discord();
#endif
        auto launch_request = emuenv.take_app_launch_request();
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            const auto shared_event = sdl::process_event(emuenv, event, true);
            if (event.type == SDL_EVENT_DROP_COMPLETE) {
                if (frontend_state.screen == FrontendScreen::AppSelector)
                    handle_app_selector_event(emuenv, frontend_state, window, event,
                        shared_event.vita_button, running);
                continue;
            }
            if (shared_event.fullscreen_changed)
                sdl::update_viewport(window, emuenv.cfg.current_config.stretch_the_display_area,
                    emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect, sdl::is_window_fullscreen(window));
            if (event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED)
                sdl::update_viewport(window, emuenv.cfg.current_config.stretch_the_display_area,
                    emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect, sdl::is_window_fullscreen(window));
            if (shared_event.outcome == sdl::EventOutcome::QuitRequested) {
                running = false;
                continue;
            }
            if (!running || launch_request)
                continue;
            if (frontend_state.screen == FrontendScreen::UserSelector)
                handle_user_selector_event(emuenv, frontend_state, window, event, shared_event.vita_button);
            else
                handle_app_selector_event(emuenv, frontend_state, window, event,
                    shared_event.vita_button, running);
            launch_request = emuenv.take_app_launch_request();
        }

        if (!running)
            return Success;

        if (launch_request) {
            suspend_app_selector(window);
            const auto result = run(emuenv, session, *window,
                std::move(*launch_request), hooks);
            if (result.window_closed)
                return result.exit_code;

            if (result.exit_code != Success && !result.app_exited)
                LOG_ERROR("App launch failed with code {}; returning to the app selector.", result.exit_code);

            sdl::update_viewport(window, emuenv.cfg.current_config.stretch_the_display_area,
                emuenv.cfg.current_config.fullscreen_hd_res_pixel_perfect, sdl::is_window_fullscreen(window));
            sdl::set_default_window_title(window);
            if (!resume_app_selector(emuenv, window))
                return SDLInitFailed;
            continue;
        }

        if (frontend_state.screen == FrontendScreen::UserSelector)
            render_user_selector(emuenv);
        else
            render_app_selector(emuenv, window);
        SDL_Delay(16);
    }
    return Success;
}

int run_frontend(EmuEnvState &emuenv) {
    if (!app::ensure_current_user(emuenv)) {
        LOG_ERROR("Could not initialize the current user for the SDL frontend.");
        return SDLInitFailed;
    }
    app::load_app_times(emuenv);

    MainWindow main_window;
#if USE_DISCORD
    struct DiscordShutdownGuard {
        ~DiscordShutdownGuard() {
            discordrpc::shutdown();
        }
    };
    [[maybe_unused]] DiscordShutdownGuard discord_shutdown_guard;
#endif
    if (!main_window.initialize(emuenv))
        return SDLInitFailed;
    const int result = run_frontend_loop(emuenv, main_window);
    main_window.destroy(emuenv);
    return result;
}

} // namespace sdl_frontend

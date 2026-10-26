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

#include <emuenv/app_launch_request.h>
#include <sdl-frontend/state.h>

#include <cstdint>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_render.h>

namespace sdl_frontend {

namespace ui {
void draw_background(SDL_Renderer *renderer, const SDL_FRect &rect, SDL_Color color);
void draw_inset_border(SDL_Renderer *renderer, const SDL_FRect &rect, float inset_x, float inset_y,
    SDL_Color color);
void draw_rect(SDL_Renderer *renderer, const SDL_FRect &rect, SDL_Color color);
void draw_scrollbar(SDL_Renderer *renderer, const SDL_FRect &track, const SDL_FRect &thumb,
    SDL_Color track_color, SDL_Color thumb_color);
void draw_selection_highlight(SDL_Renderer *renderer, const SDL_FRect &rect, SDL_Color fill_color,
    const SDL_Color *outline_color = nullptr);
bool point_in_rect(const SDL_FRect &rect, float x, float y);
bool window_to_render_coordinates(SDL_Renderer *renderer, float window_x, float window_y,
    float &render_x, float &render_y);
} // namespace ui

void destroy_app_selector(SDL_Window *window);
void handle_app_selector_event(EmuEnvState &emuenv, FrontendState &state, SDL_Window *window, const SDL_Event &event,
    uint32_t vita_button, bool &running);
bool initialize_app_selector(EmuEnvState &emuenv, SDL_Window *window);
void render_app_selector(EmuEnvState &emuenv, SDL_Window *window);
bool resume_app_selector(EmuEnvState &emuenv, SDL_Window *window);

// Boots a launch request in a caller-owned window until the app exits or the window closes,
// following in-process relaunches. The result records the exit code and how the session ended.
SessionResult run(EmuEnvState &emuenv, app::AppSessionController &session, SDL_Window &window,
    AppLaunchRequest launch_request, const Hooks &hooks = {});
int run_frontend(EmuEnvState &emuenv);
bool run_initial_setup(EmuEnvState &emuenv, SDL_Window *window);
void suspend_app_selector(EmuEnvState &emuenv, SDL_Window *window);

} // namespace sdl_frontend

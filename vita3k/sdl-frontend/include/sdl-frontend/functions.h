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

#include <SDL3/SDL_events.h>

namespace sdl_frontend {

// Boots a launch request in a caller-owned window until the app exits or the window closes,
// following in-process relaunches. The result records the exit code and how the session ended.
SessionResult run(EmuEnvState &emuenv, app::AppSessionController &session, SDL_Window &window,
    AppLaunchRequest launch_request, const Hooks &hooks = {});
int run_frontend(EmuEnvState &emuenv);

} // namespace sdl_frontend

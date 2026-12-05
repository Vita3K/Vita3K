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

#include <sdl/functions.h>
#include <util/log.h>

#if defined(_WIN32) && !defined(__ANDROID__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <conio.h>

#include <cstdio>

namespace sdl {

void init_console() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        AllocConsole();

    FILE *stream = nullptr;
    freopen_s(&stream, "CONIN$", "r", stdin);
    freopen_s(&stream, "CONOUT$", "w", stdout);
    freopen_s(&stream, "CONOUT$", "w", stderr);
}

void wait_for_console_key() {
    LOG_INFO("Press any key to exit...");
    static_cast<void>(_getch());
}

} // namespace sdl
#endif

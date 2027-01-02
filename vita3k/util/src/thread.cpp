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

#include <util/thread.h>

#include <algorithm>
#include <array>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <pthread.h>
#endif

void util::set_current_thread_name(std::string_view name) {
#ifdef _WIN32
    std::array<wchar_t, 64> wide{};
    MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size() - 1));
    SetThreadDescription(GetCurrentThread(), wide.data());
#else
    std::array<char, 16> cut{};
    std::ranges::copy(name.substr(0, cut.size() - 1), cut.begin());
#ifdef __APPLE__
    pthread_setname_np(cut.data());
#else
    pthread_setname_np(pthread_self(), cut.data());
#endif
#endif
}

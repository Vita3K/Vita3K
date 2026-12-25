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

#include <filesystem>
#include <string>
#include <vector>

enum class AppLaunchReason {
    User,
    LoadExec,
    ProcessExit,
};

struct AppLaunchRequest {
    std::string app_path{};
    // When set, the app is read from this image instead of ux0:app/<app_path>
    std::filesystem::path image_path{};
    std::string self_path{};
    std::vector<std::string> argv{};
    AppLaunchReason reason = AppLaunchReason::User;
    // For ProcessExit, the code the guest exited with
    int exit_code = 0;
};

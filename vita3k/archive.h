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

#include <util/fs.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

struct EmuEnvState;
namespace sfo {
struct SfoAppInfo;
}

using ReinstallCallback = std::function<bool(const std::string &title, const std::string &title_id)>;

struct ArchiveContents {
    std::optional<float> count;
    std::optional<float> current;
    std::optional<float> progress;
};

struct ContentInfo {
    std::string title;
    std::string title_id;
    std::string category;
    std::string content_id;
    std::string path;
    bool state = false;
};

std::vector<ContentInfo> install_archive(EmuEnvState &emuenv, const fs::path &archive_path, const std::function<void(ArchiveContents)> &progress_callback = nullptr, const ReinstallCallback &reinstall_callback = nullptr);
uint32_t install_contents(EmuEnvState &emuenv, const fs::path &path, const std::function<void(const std::string &, const std::string &)> &installed_callback = nullptr);
bool install_content(EmuEnvState &emuenv, const fs::path &content_path);
bool install_content(EmuEnvState &emuenv, const fs::path &content_path, sfo::SfoAppInfo &app_info);

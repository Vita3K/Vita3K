// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <packages/license.h>
#include <packages/npdrm.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace authmgr {

enum class ApplicationLicenseStatus {
    NotFound,
    Ready,
    ActivationUnavailable,
    Invalid
};

struct ApplicationLicenseInfo {
    fs::path file;
    std::optional<std::array<uint8_t, 16>> key;
};

bool decrypt_bind_data(std::span<uint8_t> data, std::span<const uint8_t> seed);
bool decrypt_ekc(std::span<uint8_t> data, uint32_t key_index);
ApplicationLicenseStatus resolve_application_license(const fs::path &vita_fs_path, const std::string &title_id,
    const std::string &content_id, ApplicationLicenseInfo &info);

} // namespace authmgr

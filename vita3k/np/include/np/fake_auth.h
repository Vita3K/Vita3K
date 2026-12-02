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

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

struct Config;

namespace np {
inline constexpr std::size_t fake_psn_ticket_size = 256;
using FakePsnTicket = std::array<std::uint8_t, fake_psn_ticket_size>;

// A random UUID v4 identifies a persistent emulator user profile, not hardware.
std::optional<std::string> generate_profile_uuid();
bool valid_profile_uuid(std::string_view uuid);
// Keep the UUID-to-ID mapping stable when renaming or moving a profile.
std::optional<std::uint64_t> profile_account_id(std::string_view profile_uuid);

// Identity is read from the active profile and RegMgr, never from ticket settings.
std::optional<FakePsnTicket> make_fake_psn_ticket(const Config &cfg, std::uint64_t account_id,
    std::string_view online_id, std::string_view country, std::string_view requested_service_id);
} // namespace np

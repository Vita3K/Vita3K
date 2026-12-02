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

// Build once per authentication request; failure is reported through its callback.
std::optional<FakePsnTicket> make_fake_psn_ticket(const Config &cfg, std::string_view profile_uuid, std::string_view requested_service_id);

struct FakePsnIdentity {
    std::array<std::uint8_t, 8> account_id;
    std::string online_id;
};

// A random UUID v4 identifies a persistent emulator user profile, not hardware.
std::optional<std::string> generate_profile_uuid();
bool valid_profile_uuid(std::string_view uuid);

// Identity only, not proof of ownership.
bool valid_fake_psn_online_id(std::string_view online_id);
// Online ID is independent of the machine/account identity. Empty means Vita3K.
std::optional<std::string> fake_psn_online_id(std::string_view online_id);
std::optional<FakePsnIdentity> fake_psn_identity(std::string_view profile_uuid, std::string_view online_id = {});
} // namespace np

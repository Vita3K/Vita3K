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

#include <config/state.h>
#include <np/fake_auth.h>
#include <util/hash.h>
#include <util/log.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <openssl/rand.h>

std::optional<std::string> np::generate_profile_uuid() {
    std::array<std::uint8_t, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        LOG_ERROR("Failed to generate profile UUID");
        return std::nullopt;
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40; // UUID version 4.
    bytes[8] = (bytes[8] & 0x3f) | 0x80; // RFC 9562 variant.
    const auto hex = hex_string(bytes);
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4)
        + "-" + hex.substr(16, 4) + "-" + hex.substr(20);
}

bool np::valid_profile_uuid(std::string_view uuid) {
    if (uuid.size() != 36 || uuid[14] != '4'
        || std::string_view("89abAB").find(uuid[19]) == std::string_view::npos)
        return false;
    for (size_t i = 0; i < uuid.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (uuid[i] != '-')
                return false;
        } else if (std::string_view("0123456789abcdefABCDEF").find(uuid[i]) == std::string_view::npos) {
            return false;
        }
    }
    return true;
}

std::optional<std::uint64_t> np::profile_account_id(std::string_view profile_uuid) {
    if (!valid_profile_uuid(profile_uuid))
        return std::nullopt;
    std::string canonical_uuid(profile_uuid);
    for (auto &c : canonical_uuid) {
        if (c >= 'A' && c <= 'F')
            c += 'a' - 'A';
    }
    // Keep this domain and byte encoding unchanged to preserve profile Account IDs.
    const std::string seed = "Vita3K/fake-psn-profile/v1:" + canonical_uuid;
    const auto hash = sha256(seed.data(), seed.size());
    std::uint64_t account_id = 0;
    for (size_t i = 0; i < sizeof(account_id); ++i)
        account_id = (account_id << 8) | hash[i];
    return account_id;
}

std::optional<np::FakePsnTicket> np::make_fake_psn_ticket(const Config &cfg, std::uint64_t account_id,
    std::string_view online_id, std::string_view country, std::string_view requested_service_id) {
    constexpr auto ticket_size = fake_psn_ticket_size;
    const std::string service_id = cfg.fake_psn_custom_service_id
        ? cfg.fake_psn_service_id
        : std::string(requested_service_id);
    const auto letter = [](unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    const auto domain_char = [&](unsigned char c) { return letter(c) || (c >= '0' && c <= '9'); };
    const auto printable = [](unsigned char c) { return c >= 0x20 && c <= 0x7e; };
    if (country.size() != 2 || cfg.fake_psn_domain.size() != 2
        || service_id.empty() || service_id.size() > 24
        || cfg.fake_psn_validity_seconds < 1 || cfg.fake_psn_validity_seconds > 86400
        || !std::all_of(country.begin(), country.end(), letter)
        || !std::all_of(cfg.fake_psn_domain.begin(), cfg.fake_psn_domain.end(), domain_char)
        || !std::all_of(service_id.begin(), service_id.end(), printable)) {
        LOG_ERROR("FAKE PSN AUTH: invalid country/region, service ID or validity (1..86400 seconds)");
        return std::nullopt;
    }
    // Match sceNpManagerGetNpId: use the profile name verbatim, without truncation.
    if (account_id == 0 || online_id.empty() || online_id.size() > 16
        || online_id.find('\0') != std::string_view::npos) {
        LOG_ERROR("FAKE PSN AUTH: invalid active profile identity (name must fit 16 bytes)");
        return std::nullopt;
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();
    FakePsnTicket ticket{};
    auto be16 = [&](size_t offset, uint16_t value) {
        ticket[offset] = value >> 8;
        ticket[offset + 1] = value;
    };
    auto be32 = [&](size_t offset, uint32_t value) {
        for (size_t i = 0; i < 4; ++i)
            ticket[offset + i] = value >> (24 - 8 * i);
    };
    auto be64 = [&](size_t offset, uint64_t value) {
        for (size_t i = 0; i < 8; ++i)
            ticket[offset + i] = value >> (56 - 8 * i);
    };
    ticket[0] = 0x31;
    be32(4, ticket_size - 8);
    be16(8, 0x3000);
    be16(10, 164);
    size_t cursor = 12;
    auto field = [&](uint16_t type, uint16_t size, const char *text = nullptr) {
        be16(cursor, type);
        be16(cursor + 2, size);
        if (text)
            std::memcpy(ticket.data() + cursor + 4, text, std::min<size_t>(std::strlen(text), size));
        cursor += 4 + size;
    };
    field(8, 20, "VITA3K-TEST-TICKET");
    field(1, 4);
    field(7, 8);
    be64(cursor - 8, now_ms);
    field(7, 8);
    be64(cursor - 8, now_ms + uint64_t(cfg.fake_psn_validity_seconds) * 1000);
    field(2, 8);
    be64(cursor - 8, account_id);
    // The online ID occupies the fixed 32-byte string field at ticket offset 84.
    field(4, 32, std::string(online_id).c_str());
    field(8, 4, std::string(country).c_str());
    field(4, 4, cfg.fake_psn_domain.c_str());
    field(8, 24, service_id.c_str());
    field(1, 4);
    field(0, 0);
    field(0, 0);
    LOG_WARN("FAKE PSN AUTH: generated unsigned {}-byte ticket", ticket_size);
    return ticket;
}

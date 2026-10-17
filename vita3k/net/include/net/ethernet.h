// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace net_ethernet {

using Address = std::array<uint8_t, 6>;
inline constexpr uint16_t IPV4 = 0x0800;
inline constexpr uint16_t ARP = 0x0806;
inline constexpr Address BROADCAST{ 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

struct Frame {
    Address destination;
    Address source;
    uint16_t ether_type;
    std::optional<uint16_t> vlan_tci;
    std::span<const uint8_t> payload; // Refers to the frame supplied to decode.
};

std::vector<uint8_t> encode(const Address &destination, const Address &source,
    uint16_t ether_type, std::span<const uint8_t> payload);
std::optional<Frame> decode(std::span<const uint8_t> bytes);

} // namespace net_ethernet

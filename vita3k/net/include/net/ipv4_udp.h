// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace net_ipv4_udp {

using Address = std::array<uint8_t, 4>;

struct Datagram {
    Address source;
    Address destination;
    uint16_t source_port;
    uint16_t destination_port;
    std::span<const uint8_t> payload; // Refers to the packet supplied to decode.
};

std::optional<std::vector<uint8_t>> encode(const Address &source, const Address &destination,
    uint16_t source_port, uint16_t destination_port, uint16_t identification, uint8_t ttl,
    std::span<const uint8_t> payload);

std::optional<Datagram> decode(std::span<const uint8_t> packet);

} // namespace net_ipv4_udp

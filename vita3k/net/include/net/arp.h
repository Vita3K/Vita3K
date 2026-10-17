// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace net_arp {

using EthernetAddress = std::array<uint8_t, 6>;
using Ipv4Address = std::array<uint8_t, 4>;
using PacketBytes = std::array<uint8_t, 28>;
using EthernetFrame = std::array<uint8_t, 60>;

struct Packet {
    uint16_t operation;
    EthernetAddress sender_hardware;
    Ipv4Address sender_ip;
    EthernetAddress target_hardware;
    Ipv4Address target_ip;
};

PacketBytes make_request(const EthernetAddress &sender_hardware, const Ipv4Address &sender_ip,
    const Ipv4Address &target_ip);
std::optional<Packet> parse_packet(std::span<const uint8_t> bytes);
EthernetFrame make_ethernet_request(const EthernetAddress &sender_hardware, const Ipv4Address &sender_ip,
    const Ipv4Address &target_ip);
std::optional<PacketBytes> extract_ethernet_packet(std::span<const uint8_t> frame);

} // namespace net_arp

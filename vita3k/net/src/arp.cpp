// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/arp.h>
#include <net/ethernet.h>

#include <algorithm>

namespace net_arp {

PacketBytes make_request(const EthernetAddress &sender_hardware, const Ipv4Address &sender_ip,
    const Ipv4Address &target_ip) {
    PacketBytes bytes{};
    bytes[1] = 1;
    bytes[2] = 0x08;
    bytes[4] = 6;
    bytes[5] = 4;
    bytes[7] = 1;
    std::copy(sender_hardware.begin(), sender_hardware.end(), bytes.begin() + 8);
    std::copy(sender_ip.begin(), sender_ip.end(), bytes.begin() + 14);
    std::copy(target_ip.begin(), target_ip.end(), bytes.begin() + 24);
    return bytes;
}

std::optional<Packet> parse_packet(std::span<const uint8_t> bytes) {
    if (bytes.size() < PacketBytes{}.size() || bytes[0] != 0 || bytes[1] != 1 || bytes[2] != 0x08 || bytes[3] != 0 || bytes[4] != 6 || bytes[5] != 4)
        return std::nullopt;

    Packet packet{};
    packet.operation = static_cast<uint16_t>((static_cast<uint16_t>(bytes[6]) << 8) | bytes[7]);
    std::copy_n(bytes.begin() + 8, packet.sender_hardware.size(), packet.sender_hardware.begin());
    std::copy_n(bytes.begin() + 14, packet.sender_ip.size(), packet.sender_ip.begin());
    std::copy_n(bytes.begin() + 18, packet.target_hardware.size(), packet.target_hardware.begin());
    std::copy_n(bytes.begin() + 24, packet.target_ip.size(), packet.target_ip.begin());
    return packet;
}

EthernetFrame make_ethernet_request(const EthernetAddress &sender_hardware, const Ipv4Address &sender_ip,
    const Ipv4Address &target_ip) {
    EthernetFrame frame{};
    const auto packet = make_request(sender_hardware, sender_ip, target_ip);
    const auto encoded = net_ethernet::encode(net_ethernet::BROADCAST, sender_hardware, net_ethernet::ARP, packet);
    std::copy(encoded.begin(), encoded.end(), frame.begin());
    return frame;
}

std::optional<PacketBytes> extract_ethernet_packet(std::span<const uint8_t> frame) {
    const auto decoded = net_ethernet::decode(frame);
    if (!decoded || decoded->ether_type != net_ethernet::ARP || decoded->payload.size() < PacketBytes{}.size())
        return std::nullopt;
    const auto payload = decoded->payload;
    if (!parse_packet(payload))
        return std::nullopt;
    PacketBytes packet{};
    std::copy_n(payload.begin(), packet.size(), packet.begin());
    return packet;
}

} // namespace net_arp

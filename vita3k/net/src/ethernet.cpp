// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/ethernet.h>

#include <algorithm>
#include <stdexcept>

namespace net_ethernet {
namespace {
constexpr size_t header_size = 14;
constexpr size_t minimum_frame_size = 60;
constexpr uint16_t vlan_8021q = 0x8100;
constexpr uint16_t vlan_8021ad = 0x88a8;

uint16_t read_u16(std::span<const uint8_t> bytes, size_t offset) {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) | bytes[offset + 1]);
}
} // namespace

std::vector<uint8_t> encode(const Address &destination, const Address &source,
    uint16_t ether_type, std::span<const uint8_t> payload) {
    std::vector<uint8_t> frame;
    if (payload.size() > frame.max_size() - header_size)
        throw std::length_error("Ethernet frame exceeds maximum vector size");
    frame.resize(std::max(minimum_frame_size, header_size + payload.size()));
    std::copy(destination.begin(), destination.end(), frame.begin());
    std::copy(source.begin(), source.end(), frame.begin() + 6);
    frame[12] = static_cast<uint8_t>(ether_type >> 8);
    frame[13] = static_cast<uint8_t>(ether_type);
    std::copy(payload.begin(), payload.end(), frame.begin() + header_size);
    return frame;
}

std::optional<Frame> decode(std::span<const uint8_t> bytes) {
    if (bytes.size() < header_size)
        return std::nullopt;
    Frame frame{};
    std::copy_n(bytes.begin(), frame.destination.size(), frame.destination.begin());
    std::copy_n(bytes.begin() + 6, frame.source.size(), frame.source.begin());
    frame.ether_type = read_u16(bytes, 12);
    size_t payload_offset = header_size;
    if (frame.ether_type == vlan_8021q || frame.ether_type == vlan_8021ad) {
        if (bytes.size() < header_size + 4)
            return std::nullopt;
        frame.vlan_tci = read_u16(bytes, 14);
        frame.ether_type = read_u16(bytes, 16);
        payload_offset += 4;
    }
    frame.payload = bytes.subspan(payload_offset);
    return frame;
}

} // namespace net_ethernet

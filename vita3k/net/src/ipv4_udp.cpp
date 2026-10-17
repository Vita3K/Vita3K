// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/ipv4_udp.h>

#include <algorithm>

namespace net_ipv4_udp {
namespace {
constexpr size_t ipv4_header_size = 20;
constexpr size_t udp_header_size = 8;
constexpr size_t max_ipv4_packet_size = 65535;
constexpr uint8_t udp_protocol = 17;

uint16_t read_u16(std::span<const uint8_t> bytes, size_t offset) {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) | bytes[offset + 1]);
}

void write_u16(std::span<uint8_t> bytes, size_t offset, uint16_t value) {
    bytes[offset] = static_cast<uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<uint8_t>(value);
}

uint32_t checksum_sum(std::span<const uint8_t> bytes, uint32_t sum = 0) {
    size_t i = 0;
    for (; i + 1 < bytes.size(); i += 2)
        sum += read_u16(bytes, i);
    if (i < bytes.size())
        sum += static_cast<uint16_t>(bytes[i]) << 8;
    return sum;
}

uint16_t finish_checksum(uint32_t sum) {
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

uint32_t udp_pseudo_header_sum(const Address &source, const Address &destination, uint16_t length) {
    return checksum_sum(destination, checksum_sum(source)) + udp_protocol + length;
}
} // namespace

std::optional<std::vector<uint8_t>> encode(const Address &source, const Address &destination,
    uint16_t source_port, uint16_t destination_port, uint16_t identification, uint8_t ttl,
    std::span<const uint8_t> payload) {
    if (payload.size() > max_ipv4_packet_size - ipv4_header_size - udp_header_size)
        return std::nullopt;

    const auto udp_length = static_cast<uint16_t>(udp_header_size + payload.size());
    std::vector<uint8_t> packet(ipv4_header_size + udp_length);
    auto bytes = std::span(packet);
    bytes[0] = 0x45;
    write_u16(bytes, 2, static_cast<uint16_t>(packet.size()));
    write_u16(bytes, 4, identification);
    bytes[8] = ttl;
    bytes[9] = udp_protocol;
    std::copy(source.begin(), source.end(), bytes.begin() + 12);
    std::copy(destination.begin(), destination.end(), bytes.begin() + 16);
    write_u16(bytes, 10, finish_checksum(checksum_sum(bytes.first(ipv4_header_size))));

    auto udp = bytes.subspan(ipv4_header_size);
    write_u16(udp, 0, source_port);
    write_u16(udp, 2, destination_port);
    write_u16(udp, 4, udp_length);
    std::copy(payload.begin(), payload.end(), udp.begin() + udp_header_size);
    const uint16_t checksum = finish_checksum(checksum_sum(udp, udp_pseudo_header_sum(source, destination, udp_length)));
    write_u16(udp, 6, checksum == 0 ? 0xFFFF : checksum);
    return packet;
}

std::optional<Datagram> decode(std::span<const uint8_t> packet) {
    if (packet.size() < ipv4_header_size || (packet[0] >> 4) != 4)
        return std::nullopt;
    const size_t header_size = (packet[0] & 0x0F) * 4;
    if (header_size < ipv4_header_size || packet.size() < header_size)
        return std::nullopt;
    const size_t total_length = read_u16(packet, 2);
    if (total_length < header_size + udp_header_size || total_length > packet.size()
        || packet[9] != udp_protocol || (read_u16(packet, 6) & 0xBFFFu) != 0
        || finish_checksum(checksum_sum(packet.first(header_size))) != 0)
        return std::nullopt;

    const auto udp = packet.subspan(header_size, total_length - header_size);
    const uint16_t udp_length = read_u16(udp, 4);
    if (udp_length < udp_header_size || udp_length > udp.size())
        return std::nullopt;
    Datagram result{};
    std::copy_n(packet.begin() + 12, result.source.size(), result.source.begin());
    std::copy_n(packet.begin() + 16, result.destination.size(), result.destination.begin());
    result.source_port = read_u16(udp, 0);
    result.destination_port = read_u16(udp, 2);
    if (read_u16(udp, 6) != 0
        && finish_checksum(checksum_sum(udp.first(udp_length), udp_pseudo_header_sum(result.source, result.destination, udp_length))) != 0)
        return std::nullopt;
    result.payload = udp.subspan(udp_header_size, udp_length - udp_header_size);
    return result;
}

} // namespace net_ipv4_udp

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/virtual_wifi.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace virtual_wifi {
namespace {

struct Header {
    uint32_t input_size;
    uint32_t output_size;
};

struct SsidEntry {
    uint32_t length;
    char bytes[32];
};

struct ScanRequest {
    Header header;
    uint32_t options;
    uint16_t mode;
    uint8_t channels[14];
    uint8_t bss_type;
    uint8_t ssid_count;
    uint8_t padding[6];
    SsidEntry ssids[10];
    uint32_t dwell_min;
    uint32_t dwell_max;
    uint8_t channel_mask[32];
    uint32_t custom_ie_size;
    uint8_t reserved[4];
};

struct ConnectRequest {
    Header header;
    uint32_t options;
    uint32_t ssid_length;
    char ssid[32];
    uint32_t auth_mode;
    uint32_t security_mode;
    uint32_t wep_key_type;
    uint32_t wep_key_index;
    uint8_t wep_keys[52];
    uint8_t wpa_key[63];
    uint8_t wpa_key_format;
    uint8_t channel;
    uint8_t padding[3];
    uint32_t probe_ie_size;
    uint32_t assoc_ie_size;
};

static_assert(sizeof(ScanRequest) == 444);
static_assert(offsetof(ScanRequest, ssids) == 0x24);
static_assert(offsetof(ScanRequest, custom_ie_size) == 0x1b4);
static_assert(sizeof(ConnectRequest) == 192);
static_assert(offsetof(ConnectRequest, security_mode) == 0x34);
static_assert(offsetof(ConnectRequest, channel) == 0xb4);

bool valid_ssid(const std::optional<std::string> &ssid) {
    return ssid && !ssid->empty() && ssid->size() <= 32 && ssid->find('\0') == std::string::npos;
}

BssRecord make_bss(const std::string &ssid) {
    BssRecord bss{};
    bss.record_size = sizeof(bss);
    bss.ssid_length = static_cast<uint32_t>(ssid.size());
    std::copy(ssid.begin(), ssid.end(), bss.ssid);
    uint64_t hash = 14695981039346656037ull;
    for (const unsigned char ch : ssid) {
        hash ^= ch;
        hash *= 1099511628211ull;
    }
    bss.bssid[0] = 0x02;
    for (size_t i = 1; i < sizeof(bss.bssid); ++i)
        bss.bssid[i] = static_cast<uint8_t>(hash >> ((i - 1) * 8));
    bss.channel = 1;
    bss.bss_type = 1;
    bss.capability = 1;
    bss.rssi_dbm = -55;
    bss.rssi_percent = 80;
    bss.beacon_interval = 100;
    constexpr std::array<uint8_t, 4> rates{ 0x82, 0x84, 0x8b, 0x96 };
    std::copy(rates.begin(), rates.end(), bss.rates);
    return bss;
}

bool valid_header(const Header &header, size_t capacity, size_t minimum_input, size_t minimum_output) {
    return header.input_size >= minimum_input && header.input_size <= capacity
        && header.output_size >= minimum_output && header.output_size <= capacity;
}

} // namespace

Result scan(std::span<uint8_t> buffer, const std::optional<std::string> &host_ssid) {
    if (buffer.size() < sizeof(ScanRequest))
        return Result::invalid;
    ScanRequest request{};
    std::memcpy(&request, buffer.data(), sizeof(request));
    if (!valid_header(request.header, buffer.size(), sizeof(request), 12)
        || request.ssid_count > std::size(request.ssids))
        return Result::invalid;
    if (request.options != 0 || request.custom_ie_size != 0)
        return Result::unsupported;
    for (size_t i = 0; i < request.ssid_count; ++i) {
        if (request.ssids[i].length > sizeof(request.ssids[i].bytes))
            return Result::invalid;
    }

    bool matches = valid_ssid(host_ssid) && (request.bss_type == 0 || request.bss_type == 1);
    if (matches && request.channels[0] != 0) {
        matches = false;
        for (const auto channel : request.channels) {
            if (channel == 0)
                break;
            if (channel == 1)
                matches = true;
        }
    }
    if (matches && request.ssid_count != 0) {
        matches = false;
        for (size_t i = 0; i < request.ssid_count; ++i) {
            if (request.ssids[i].length == host_ssid->size()
                && std::memcmp(request.ssids[i].bytes, host_ssid->data(), host_ssid->size()) == 0) {
                matches = true;
                break;
            }
        }
    }
    if (matches && request.header.output_size < 12 + sizeof(BssRecord))
        return Result::invalid;
    const uint32_t count = matches ? 1 : 0;
    std::memcpy(buffer.data() + 8, &count, sizeof(count));
    if (matches) {
        const auto bss = make_bss(*host_ssid);
        std::memcpy(buffer.data() + 12, &bss, sizeof(bss));
    }
    return Result::success;
}

Result connect(std::span<uint8_t> buffer, const std::optional<std::string> &host_ssid) {
    if (buffer.size() < sizeof(ConnectRequest))
        return Result::invalid;
    ConnectRequest request{};
    std::memcpy(&request, buffer.data(), sizeof(request));
    if (!valid_header(request.header, buffer.size(), sizeof(request), 8 + sizeof(BssRecord))
        || request.ssid_length == 0 || request.ssid_length > sizeof(request.ssid))
        return Result::invalid;
    if (request.options != 0 || request.probe_ie_size != 0 || request.assoc_ie_size != 0
        || request.security_mode != 0 || request.auth_mode != 0)
        return Result::unsupported;
    if (!valid_ssid(host_ssid) || request.ssid_length != host_ssid->size()
        || std::memcmp(request.ssid, host_ssid->data(), host_ssid->size()) != 0
        || (request.channel != 0 && request.channel != 1))
        return Result::unavailable;
    const auto bss = make_bss(*host_ssid);
    std::memcpy(buffer.data() + 8, &bss, sizeof(bss));
    return Result::success;
}

} // namespace virtual_wifi

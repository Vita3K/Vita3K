// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace virtual_wifi {

enum class Result {
    success,
    invalid,
    unsupported,
    unavailable,
};

struct CipherInfo {
    uint32_t present;
    uint8_t group_cipher;
    uint8_t pairwise_cipher;
    uint8_t akm_suite;
    uint8_t pad;
    uint32_t extra;
};

struct BssRecord {
    uint16_t record_size;
    uint16_t ie_length;
    uint32_t ssid_length;
    char ssid[32];
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t bss_type;
    uint16_t capability;
    int16_t rssi_dbm;
    uint16_t rssi_percent;
    uint16_t beacon_interval;
    uint8_t rates[36];
    CipherInfo wpa;
    CipherInfo rsn;
    uint8_t trailing[16];
};

static_assert(sizeof(BssRecord) == 132);
static_assert(offsetof(BssRecord, bssid) == 0x28);
static_assert(offsetof(BssRecord, wpa) == 0x5c);

Result scan(std::span<uint8_t> buffer, const std::optional<std::string> &host_ssid);
Result connect(std::span<uint8_t> buffer, const std::optional<std::string> &host_ssid);

} // namespace virtual_wifi

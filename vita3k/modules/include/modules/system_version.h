// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <util/log.h>
#include <util/syscon_nvs.h>

#include <cstdint>
#include <format>
#include <string>

inline constexpr uint32_t COMPATIBILITY_SYSTEM_VERSION = 0x03740000;

inline uint32_t get_installed_system_version(const fs::path &vita_fs_path) {
    uint32_t version = 0;
    const auto result = syscon_nvs::read_os0_sw_version(vita_fs_path, version);
    if (!result) {
        LOG_WARN_ONCE("Could not read installed OS0 software version from virtual SNVS: {}; reporting compatibility version 3.74", result.message);
        return COMPATIBILITY_SYSTEM_VERSION;
    }
    return version;
}

inline std::string format_system_version(uint32_t version) {
    return std::format("{}.{:02X}", (version >> 24) & 0xFF, (version >> 16) & 0xFF);
}

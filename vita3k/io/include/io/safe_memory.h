// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace safe_memory {
constexpr uint32_t default_size = 64 * 1024;
constexpr uint32_t maximum_size = 1024 * 1024;

constexpr uint32_t size_for_mode(uint32_t mode) {
    switch (mode & 0x7fffffffU) {
    case 128:
    case 256:
    case 512:
    case 1024:
        return (mode & 0x7fffffffU) * 1024;
    default:
        return default_size;
    }
}

constexpr bool valid_range(int64_t offset, uint32_t size, uint32_t limit) {
    return offset >= 0 && static_cast<uint64_t>(offset) <= limit
        && size <= limit - static_cast<uint64_t>(offset);
}

inline void ensure_size(std::vector<uint8_t> &data, size_t size) {
    data.resize(std::max(data.size(), size));
}
} // namespace safe_memory
// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <mutex>

enum class WlanConfigurationOrigin {
    Default,
    Reset,
    SetConfiguration,
};

struct WlanConfigurationSnapshot {
    uint32_t value = 9;
    WlanConfigurationOrigin origin = WlanConfigurationOrigin::Default;
    int32_t request = -1;
};

class WlanConfiguration {
public:
    WlanConfigurationSnapshot get() const {
        const std::lock_guard lock(mutex);
        return state;
    }

    WlanConfigurationSnapshot set(int32_t request) {
        const std::lock_guard lock(mutex);
        const auto previous = state;
        state = { request <= 1 ? (request ? 9u : 0u) : static_cast<uint32_t>(request),
            WlanConfigurationOrigin::SetConfiguration, request };
        return previous;
    }

    void reset() {
        const std::lock_guard lock(mutex);
        state = { 9, WlanConfigurationOrigin::Reset, -1 };
    }

private:
    mutable std::mutex mutex;
    WlanConfigurationSnapshot state;
};
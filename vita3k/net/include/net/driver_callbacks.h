// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

struct NetDriverCallback {
    int32_t callback_id = 0;
    uint64_t pending_events = 0;
};

using NetDriverCallbacks = std::array<NetDriverCallback, 3>;

inline uint32_t update_net_driver_open_state(bool &opened, bool up) {
    if (opened == up)
        return 0;
    opened = up;
    return up ? 0x20000000u : 0x40000000u;
}

inline bool register_net_driver_callback(NetDriverCallbacks &callbacks, int32_t callback_id, bool clear_pending) {
    const auto existing = std::find_if(callbacks.begin(), callbacks.end(), [callback_id](const NetDriverCallback &callback) {
        return callback.callback_id == callback_id;
    });
    if (existing != callbacks.end())
        return true;

    const auto available = std::find_if(callbacks.begin(), callbacks.end(), [](const NetDriverCallback &callback) {
        return callback.callback_id == 0;
    });
    if (available == callbacks.end())
        return false;

    available->callback_id = callback_id;
    if (clear_pending)
        available->pending_events = 0;
    return true;
}

inline bool unregister_net_driver_callback(NetDriverCallbacks &callbacks, int32_t callback_id) {
    const auto callback = std::find_if(callbacks.begin(), callbacks.end(), [callback_id](const NetDriverCallback &entry) {
        return entry.callback_id == callback_id;
    });
    if (callback == callbacks.end())
        return false;
    callback->callback_id = 0;
    return true;
}

inline std::array<int32_t, 3> queue_net_driver_events(NetDriverCallbacks &callbacks, uint64_t events) {
    std::array<int32_t, 3> notified{};
    if (events == 0)
        return notified;

    for (std::size_t i = 0; i < callbacks.size(); ++i) {
        callbacks[i].pending_events |= events;
        notified[i] = callbacks[i].callback_id;
    }
    return notified;
}

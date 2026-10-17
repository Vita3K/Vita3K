// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

struct NetPsSleepCount {
    uint32_t identifier = 0;
    int32_t policy = 0;
    uint32_t count = 0;
};

static_assert(sizeof(NetPsSleepCount) == 12);

class NetPsDriverActivity {
public:
    void register_process(int32_t pid, int32_t policy) {
        const std::lock_guard lock(mutex);
        policies.try_emplace(pid, policy);
    }

    void set_policy(int32_t pid, int32_t policy) {
        const std::lock_guard lock(mutex);
        policies[pid] = policy;
    }

    std::optional<int32_t> get_policy(int32_t pid) const {
        const std::lock_guard lock(mutex);
        const auto it = policies.find(pid);
        return it == policies.end() ? std::nullopt : std::optional<int32_t>(it->second);
    }

    void record(int32_t pid, int32_t policy) {
        const std::lock_guard lock(mutex);
        policies.try_emplace(pid, policy);
        NetPsSleepCount *available = nullptr;
        for (auto &entry : counts) {
            if (entry.count != 0 && entry.identifier == static_cast<uint32_t>(pid)) {
                ++entry.count;
                return;
            }
            if (entry.count == 0)
                available = &entry;
        }
        if (available) {
            available->identifier = static_cast<uint32_t>(pid);
            available->count = 1;
        }
    }

    std::vector<NetPsSleepCount> snapshot(size_t capacity) const {
        const std::lock_guard lock(mutex);
        std::vector<NetPsSleepCount> result;
        for (size_t i = 0; i < std::min(capacity, counts.size()); ++i) {
            if (counts[i].count == 0 || counts[i].count > INT32_MAX)
                continue;
            auto entry = counts[i];
            entry.policy = policies.at(static_cast<int32_t>(entry.identifier));
            result.push_back(entry);
        }
        return result;
    }

    void clear_counts() {
        const std::lock_guard lock(mutex);
        counts.fill({});
    }

    void remove_process(int32_t pid) {
        const std::lock_guard lock(mutex);
        policies.erase(pid);
        for (auto &entry : counts) {
            if (entry.identifier == static_cast<uint32_t>(pid))
                entry = {};
        }
    }

    void reset() {
        const std::lock_guard lock(mutex);
        policies.clear();
        counts.fill({});
    }

private:
    mutable std::mutex mutex;
    std::array<NetPsSleepCount, 4> counts{};
    std::map<int32_t, int32_t> policies;
};

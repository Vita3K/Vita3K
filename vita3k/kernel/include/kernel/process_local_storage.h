// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mem/functions.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>

class ProcessLocalStorage {
public:
    enum class LookupResult {
        success,
        invalid_key,
        no_memory,
    };

    std::optional<uint32_t> register_key(MemState &mem, uint32_t size, std::string name) {
        if (name.size() > 31)
            name.resize(31);
        for (uint32_t key = 2; key < 0x20; ++key) {
            if (registrations[&mem].emplace(key, Registration{ size, name }).second)
                return key;
        }
        return std::nullopt;
    }

    std::optional<uint32_t> register_key_at(MemState &mem, uint32_t key, uint32_t size, std::string name) {
        if (key < 2 || key >= 0x20)
            return std::nullopt;
        if (name.size() > 31)
            name.resize(31);
        if (!registrations[&mem].emplace(key, Registration{ size, std::move(name) }).second)
            return std::nullopt;
        return key;
    }

    LookupResult get_or_create(MemState &mem, uint32_t key, bool create, Address &address) {
        address = 0;
        if (key >= 0x20)
            return LookupResult::invalid_key;

        const auto process = blocks.find(&mem);
        if (process != blocks.end()) {
            const auto block = process->second.find(key);
            if (block != process->second.end()) {
                address = block->second.get();
                return LookupResult::success;
            }
        }
        if (!create)
            return LookupResult::success;

        const auto registrations_for_process = registrations.find(&mem);
        if (registrations_for_process == registrations.end())
            return LookupResult::invalid_key;
        const auto registration = registrations_for_process->second.find(key);
        if (registration == registrations_for_process->second.end() || !registration->second.size
            || registration->second.size > std::numeric_limits<uint32_t>::max() - 0xFFF)
            return LookupResult::invalid_key;

        const Address storage = alloc(mem, registration->second.size, registration->second.name.c_str());
        if (!storage)
            return LookupResult::no_memory;
        std::memset(Ptr<void>(storage).get(mem), 0, registration->second.size);
        blocks[&mem].emplace(key, Block(storage, [&mem](Address ptr) { free(mem, ptr); }));
        address = storage;
        return LookupResult::success;
    }

    void clear(MemState &mem) {
        blocks.erase(&mem);
        registrations.erase(&mem);
    }
    void clear() {
        blocks.clear();
        registrations.clear();
    }

private:
    struct Registration {
        uint32_t size;
        std::string name;
    };

    std::map<const MemState *, std::map<uint32_t, Registration>> registrations;
    std::map<const MemState *, std::map<uint32_t, Block>> blocks;
};

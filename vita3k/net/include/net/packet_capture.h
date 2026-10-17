// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace net_utils {
struct AssignedAddr;
}

class PacketCapture {
public:
    static std::unique_ptr<PacketCapture> open(const net_utils::AssignedAddr &adapter, const char *filter, int &error);
    ~PacketCapture();

    PacketCapture(const PacketCapture &) = delete;
    PacketCapture &operator=(const PacketCapture &) = delete;

    // The frame remains valid until the next read or destruction of this capture.
    int read(std::span<const uint8_t> &frame);
    int send(std::span<const uint8_t> frame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    explicit PacketCapture(std::unique_ptr<Impl> impl);
};

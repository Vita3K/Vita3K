// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <net/arp.h>
#include <net/socket.h>

#include <memory>
#include <string>

namespace net_utils {
struct AssignedAddr;
}

struct ArpSocket final : Socket {
    static std::shared_ptr<ArpSocket> create(const net_utils::AssignedAddr &adapter, int &error);
    static std::shared_ptr<ArpSocket> create_host_backed();
    ~ArpSocket() override;

    int send_probe(const net_arp::Ipv4Address &sender, const net_arp::Ipv4Address &target);
    bool has_virtual_readiness() const override;
    uint32_t poll_virtual_events() override;
    int abort(int flags) override;
    int close() override;
    int shutdown_socket(int how) override;
    int bind(const SceNetSockaddr *addr, unsigned int addrlen) override;
    int send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) override;
    int recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) override;
    int set_socket_options(int level, int optname, const void *optval, unsigned int optlen) override;
    int get_socket_options(int level, int optname, void *optval, unsigned int *optlen) override;
    int connect(const SceNetSockaddr *addr, unsigned int addrlen) override;
    SocketPtr accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) override;
    int listen(int backlog) override;
    int get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) override;
    int get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    explicit ArpSocket(std::unique_ptr<Impl> impl);
};

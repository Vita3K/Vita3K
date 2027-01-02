// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <net/socket.h>

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>

struct DhcpHostConfiguration {
    uint32_t address;
    uint32_t mask;
    uint32_t gateway;
    std::array<uint32_t, 2> dns;
};

class DhcpSocket final : public Socket {
public:
    using HostConfiguration = std::function<std::optional<DhcpHostConfiguration>()>;
    using InterfaceHostConfiguration = std::function<std::optional<DhcpHostConfiguration>(NetPsInterfaceIndex)>;
    explicit DhcpSocket(NetPsInterfaceIndex interface_index, HostConfiguration host);
    explicit DhcpSocket(InterfaceHostConfiguration host);

    int abort(int flags) override;
    int close() override;
    int shutdown_socket(int) override { return SCE_NET_ERROR_EOPNOTSUPP; }
    int bind(const SceNetSockaddr *addr, unsigned int addrlen) override;
    int send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) override;
    int recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) override;
    int set_socket_options(int level, int optname, const void *value, unsigned int len) override;
    int get_socket_options(int level, int optname, void *value, unsigned int *len) override;
    int connect(const SceNetSockaddr *, unsigned int) override { return SCE_NET_ERROR_EOPNOTSUPP; }
    SocketPtr accept(SceNetSockaddr *, unsigned int *, int &err) override {
        err = SCE_NET_ERROR_EOPNOTSUPP;
        return {};
    }
    int listen(int) override { return SCE_NET_ERROR_EOPNOTSUPP; }
    int get_peer_address(SceNetSockaddr *, unsigned int *) override { return SCE_NET_ERROR_ENOTCONN; }
    int get_socket_address(SceNetSockaddr *addr, unsigned int *len) override;
    bool has_virtual_readiness() const override { return true; }
    uint32_t poll_virtual_events() override;

private:
    struct Reply {
        uint32_t server;
        std::array<uint8_t, 300> data;
    };

    const NetPsInterfaceIndex interface_index;
    const InterfaceHostConfiguration host;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Reply> replies;
    std::optional<int> get_option(int level, int name) const;
    bool bound = false;
    bool closed = false;
    bool interrupted = false;
    bool nonblocking = false;
    bool broadcast = false;
    int reuse_port = 0;
    int thread_policy = 0;
    uint32_t multicast_interface = 0;
    uint8_t multicast_ttl = 1;
};

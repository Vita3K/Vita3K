// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <net/types.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

inline constexpr bool log_socket_lifecycle = false;

struct NetState;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <Ws2tcpip.h>
#include <iphlpapi.h>
#include <winsock2.h>
#undef s_addr
using abs_socket = SOCKET;
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
using abs_socket = int;
#endif

struct Socket;

using SocketPtr = std::shared_ptr<Socket>;

enum SceNetPsSocketFlag : uint32_t {
    SCE_NETPS_SOCKET_CONNECTED = 0x4000,
    SCE_NETPS_SOCKET_CONNECTING = 0x8000,
    SCE_NETPS_SOCKET_ERROR_NOTICE = 0x10000
};

struct Socket {
    std::string name;
    int sockopt_so_onesbcast = 0;
    std::atomic<uint32_t> sce_options{ 0 };
    std::atomic<uint32_t> sce_icm_flags{ 0 };
    std::atomic<int> sce_icm_error{ 0 };
    std::atomic<int> sce_icm_driver_index{ -1 };
    unsigned int sce_icm_waiters = 0; // Protected by the kernel mutex.
    int sce_type;

    explicit Socket(int domain, int type, int protocol)
        : sce_type(type) {}

    virtual ~Socket() = default;

    virtual int abort(int flags) = 0;
    virtual int close() = 0;
    virtual int shutdown_socket(int how) = 0;
    virtual int bind(const SceNetSockaddr *addr, unsigned int addrlen) = 0;
    virtual int send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) = 0;
    virtual int recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) = 0;
    virtual int set_socket_options(int level, int optname, const void *optval, unsigned int optlen) = 0;
    virtual int get_socket_options(int level, int optname, void *optval, unsigned int *optlen) = 0;
    virtual int connect(const SceNetSockaddr *addr, unsigned int addrlen) = 0;
    virtual SocketPtr accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) = 0;
    virtual int listen(int backlog) = 0;
    virtual int get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) = 0;
    virtual int get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) = 0;
    virtual bool has_virtual_readiness() const { return false; }
    virtual uint32_t poll_virtual_events() { return 0; }
};

// udp, tcp
struct PosixSocket : public Socket {
    abs_socket sock;
    int creation_error = 0;

    int sockopt_so_reuseport = 0;
    int sockopt_so_usecrypto = 0;
    int sockopt_so_usesignature = 0;
    int sockopt_so_tppolicy = 0;
    int sockopt_so_option_40000 = 0;
    int sockopt_so_nbio = 0;
    int sockopt_ip_ttlchk = 0;
    int sockopt_ip_maxttl = 0;
    int sockopt_tcp_mss_to_advertise = 0;
    uint32_t stack_tcp_mss_limit = 0;
    int original_tcp_maxseg = 0;
    bool original_tcp_maxseg_captured = false;

    int abort_flags = 0;
    bool is_aborted = false;
    std::mutex multicast_option_mutex;
    std::optional<uint32_t> guest_multicast_interface;

    explicit PosixSocket(int domain, int type, int protocol);

    explicit PosixSocket(abs_socket sock, int type)
        : Socket(0, type, 0)
        , sock(sock) {}

    static int translate_return_value(int retval);

    int abort(int flags) override;
    int close() override;
    int shutdown_socket(int how) override;
    int bind(const SceNetSockaddr *addr, unsigned int addrlen) override;
    int send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) override;
    int recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) override;
    int set_socket_options(int level, int optname, const void *optval, unsigned int optlen) override;
    int get_socket_options(int level, int optname, void *optval, unsigned int *optlen) override;
    int set_stack_tcp_mss_limits(uint32_t to_advertise, uint32_t from_peer);
    int set_guest_multicast_interface(uint32_t guest_interface, uint32_t host_address);
    int connect(const SceNetSockaddr *addr, unsigned int addrlen) override;
    SocketPtr accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) override;
    int listen(int backlog) override;
    int get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) override;
    int get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) override;
};

struct RouteSocket final : Socket {
    NetState &net;

    explicit RouteSocket(NetState &net);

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
};

bool build_route_table_dump(const NetState &net, int family, int interface_index, std::vector<uint8_t> &dump);

struct P2PSocket : public PosixSocket {
    explicit P2PSocket(int domain, int type, int protocol);
    explicit P2PSocket(abs_socket sock, int type)
        : PosixSocket(sock, type) {}

    int bind(const SceNetSockaddr *addr, unsigned int addrlen) override;
    int send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) override;
    int recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) override;
    int connect(const SceNetSockaddr *addr, unsigned int addrlen) override;
    SocketPtr accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) override;
    int get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) override;
    int get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) override;
};

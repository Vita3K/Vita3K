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

#include "SceNet.h"

#include <../SceAppMgr/SceAppMgr.h>

#include <appmgr/functions.h>
#include <appmgr/state.h>
#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <net/arpsocket.h>
#include <net/dhcp_socket.h>
#include <net/state.h>

#include <util/lock_and_find.h>
#include <util/net_utils.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#ifdef __APPLE__
#include "macos_net_helper.h"
#include <net/if.h>
#endif

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNet);

static constexpr bool log_socket_options = false;
static constexpr bool log_enabled = false;

template <>
std::string to_debug_str<SceNetEpollControlFlag>(const MemState &mem, SceNetEpollControlFlag type) {
    switch (type) {
    case SCE_NET_EPOLL_CTL_ADD:
        return "SCE_NET_EPOLL_CTL_ADD";
    case SCE_NET_EPOLL_CTL_MOD:
        return "SCE_NET_EPOLL_CTL_MOD";
    case SCE_NET_EPOLL_CTL_DEL:
        return "SCE_NET_EPOLL_CTL_DEL";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceNetProtocol>(const MemState &mem, SceNetProtocol type) {
    switch (type) {
    case SCE_NET_IPPROTO_IP: return "SCE_NET_IPPROTO_IP";
    case SCE_NET_IPPROTO_ICMP: return "SCE_NET_IPPROTO_ICMP";
    case SCE_NET_IPPROTO_IGMP: return "SCE_NET_IPPROTO_IGMP";
    case SCE_NET_IPPROTO_TCP: return "SCE_NET_IPPROTO_TCP";
    case SCE_NET_IPPROTO_UDP: return "SCE_NET_IPPROTO_UDP";
    case SCE_NET_SOL_SOCKET: return "SCE_NET_SOL_SOCKET";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceNetSocketType>(const MemState &mem, SceNetSocketType type) {
    switch (type) {
    case SCE_NET_SOCK_STREAM: return "SCE_NET_SOCK_STREAM";
    case SCE_NET_SOCK_DGRAM: return "SCE_NET_SOCK_DGRAM";
    case SCE_NET_SOCK_RAW: return "SCE_NET_SOCK_RAW";
    case SCE_NET_SOCK_DGRAM_P2P: return "SCE_NET_SOCK_DGRAM_P2P";
    case SCE_NET_SOCK_ARP: return "SCE_NET_SOCK_ARP";
    case SCE_NET_SOCK_STREAM_P2P: return "SCE_NET_SOCK_STREAM_P2P";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceNetSocketOption>(const MemState &mem, SceNetSocketOption type) {
    switch (type) {
    /* IP */
    case SCE_NET_IP_HDRINCL: return "SCE_NET_IP_HDRINCL or SCE_NET_TCP_MAXSEG";
    case SCE_NET_IP_TOS: return "SCE_NET_IP_TOS or SCE_NET_TCP_MSS_TO_ADVERTISE";
    case SCE_NET_IP_TTL: return "SCE_NET_IP_TTL or SCE_NET_SO_REUSEADDR";
    case SCE_NET_IP_MULTICAST_IF: return "SCE_NET_IP_MULTICAST_IF";
    case SCE_NET_IP_MULTICAST_TTL: return "SCE_NET_IP_MULTICAST_TTL";
    case SCE_NET_IP_MULTICAST_LOOP: return "SCE_NET_IP_MULTICAST_LOOP";
    case SCE_NET_IP_ADD_MEMBERSHIP: return "SCE_NET_IP_ADD_MEMBERSHIP";
    case SCE_NET_IP_DROP_MEMBERSHIP: return "SCE_NET_IP_DROP_MEMBERSHIP";
    case SCE_NET_IP_TTLCHK: return "SCE_NET_IP_TTLCHK";
    case SCE_NET_IP_MAXTTL: return "SCE_NET_IP_MAXTTL";
    /* TCP */
    case SCE_NET_TCP_NODELAY: return "SCE_NET_TCP_NODELAY";
    // case SCE_NET_TCP_MAXSEG: return "SCE_NET_TCP_MAXSEG";
    // case SCE_NET_TCP_MSS_TO_ADVERTISE: return "SCE_NET_TCP_MSS_TO_ADVERTISE";
    /* SOCKET */
    // case SCE_NET_SO_REUSEADDR: return "SCE_NET_SO_REUSEADDR";
    case SCE_NET_SO_KEEPALIVE: return "SCE_NET_SO_KEEPALIVE";
    case SCE_NET_SO_BROADCAST: return "SCE_NET_SO_BROADCAST";
    case SCE_NET_SO_LINGER: return "SCE_NET_SO_LINGER";
    case SCE_NET_SO_OOBINLINE: return "SCE_NET_SO_OOBINLINE";
    case SCE_NET_SO_REUSEPORT: return "SCE_NET_SO_REUSEPORT";
    case SCE_NET_SO_ONESBCAST: return "SCE_NET_SO_ONESBCAST";
    case SCE_NET_SO_USECRYPTO: return "SCE_NET_SO_USECRYPTO";
    case SCE_NET_SO_USESIGNATURE: return "SCE_NET_SO_USESIGNATURE";
    case SCE_NET_SO_OPTION_10000: return "SCE_NET_SO_OPTION_10000";
    case SCE_NET_SO_OPTION_20000: return "SCE_NET_SO_OPTION_20000";
    case SCE_NET_SO_OPTION_40000: return "SCE_NET_SO_OPTION_40000";
    case SCE_NET_SO_SNDBUF: return "SCE_NET_SO_SNDBUF";
    case SCE_NET_SO_RCVBUF: return "SCE_NET_SO_RCVBUF";
    case SCE_NET_SO_SNDLOWAT: return "SCE_NET_SO_SNDLOWAT";
    case SCE_NET_SO_RCVLOWAT: return "SCE_NET_SO_RCVLOWAT";
    case SCE_NET_SO_SNDTIMEO: return "SCE_NET_SO_SNDTIMEO";
    case SCE_NET_SO_RCVTIMEO: return "SCE_NET_SO_RCVTIMEO";
    case SCE_NET_SO_ERROR: return "SCE_NET_SO_ERROR";
    case SCE_NET_SO_TYPE: return "SCE_NET_SO_TYPE";
    case SCE_NET_SO_NBIO: return "SCE_NET_SO_NBIO";
    case SCE_NET_SO_TPPOLICY: return "SCE_NET_SO_TPPOLICY";
    case SCE_NET_SO_NAME: return "SCE_NET_SO_NAME";
    }
    return std::to_string(type);
}

int ret_net_errno(EmuEnvState &emuenv, int thread_id, int ret) {
    if (ret < 0) {
        const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
        if (!thread) {
            LOG_ERROR("Cannot set network errno for unknown thread {}", thread_id);
            return ret;
        }
        const auto addr = emuenv.kernel.get_thread_tls_addr(thread->cpu->mem, thread_id, TLS_NET_ERRNO);
        const int net_errno = ret & 0xff;
        if (addr && !write_guest_memory(thread->cpu->mem, addr.address(), &net_errno, sizeof(net_errno)))
            LOG_ERROR("Cannot write network errno for thread {}", thread_id);
    }

    return ret;
}

#define RET_NET_ERRNO(ret)                                \
    do {                                                  \
        int _r = ret_net_errno(emuenv, thread_id, (ret)); \
        return (_r < 0 ? RET_ERROR(_r) : _r);             \
    } while (0)

#define GET_PROCESS_NET_STATE()                                                                       \
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name); \
    if (!process_network_context)                                                                     \
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);                                                        \
    NetState &process_net = *process_network_context->net

static bool get_secondary_stream_peer(EmuEnvState &emuenv, const MemState &mem, Socket &socket, SceNetSockaddrIn &peer) {
    if (emuenv.kernel.is_primary_address_space(mem) || socket.sce_type != SCE_NET_SOCK_STREAM)
        return false;
    unsigned int peer_length = sizeof(peer);
    return socket.get_peer_address(reinterpret_cast<SceNetSockaddr *>(&peer), &peer_length) == 0;
}

static void log_secondary_stream_io(SceUID thread_id, int sid, const char *operation,
    const SceNetSockaddrIn &peer, unsigned int requested, int result = 0) {
    const uint32_t address = ntohl(peer.sin_addr.s_addr);
    if (log_enabled)
        LOG_DEBUG("NetPS secondary TCP: thread={} socket={} {} begin peer={}.{}.{}.{}:{} requested={}", thread_id, sid, operation,
            (address >> 24) & 0xFF, (address >> 16) & 0xFF, (address >> 8) & 0xFF, address & 0xFF, ntohs(peer.sin_port), requested);
}

template <typename T>
static bool read_guest_value(MemState &mem, Ptr<T> source, std::remove_const_t<T> &value) {
    return source && read_guest_memory(mem, source.address(), &value, sizeof(value));
}

static bool read_guest_string(MemState &mem, Ptr<const char> source, size_t max_length, std::string &value) {
    if (!source || max_length == 0 || max_length > std::numeric_limits<uint32_t>::max())
        return false;

    std::vector<char> buffer(max_length);
    const int length = strncpy_from_guest(mem, buffer.data(), source.address(), static_cast<uint32_t>(max_length));
    if (length < 0 || static_cast<size_t>(length) >= max_length)
        return false;

    value.assign(buffer.data(), static_cast<size_t>(length));
    return true;
}

static bool is_packet_socket(const Socket &socket) {
    return socket.sce_type != SCE_NET_SOCK_STREAM && socket.sce_type != SCE_NET_SOCK_STREAM_P2P;
}

static bool has_process_capability(const ProcessIdentity &identity, unsigned int bit) {
    if (!identity.self_auth_info || bit >= sizeof(identity.self_auth_info->capability.bytes) * 8)
        return false;

    return (identity.self_auth_info->capability.bytes[bit >> 3] >> (~bit & 7)) & 1;
}

template <typename Callback>
static void with_process_net_states(EmuEnvState &emuenv, SceUID primary_pid, Callback &&callback) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        callback(std::vector<std::pair<SceUID, NetState *>>{ { primary_pid, &emuenv.net } });
        return;
    }

    const std::lock_guard process_lock(processes->mutex);
    const std::lock_guard kernel_lock(emuenv.kernel.mutex);
    std::vector<std::pair<SceUID, NetState *>> network_states{ { primary_pid, &emuenv.net } };
    for (const auto &process : processes->processes) {
        if (process->app_id && process->state != SecondaryProcess::State::start_failed)
            network_states.emplace_back(process->pid, &process->net);
    }
    callback(network_states);
}

static int create_global_epoll(EmuEnvState &emuenv, SceUID primary_pid, SceUID owner_pid, NetState &owner_net,
    bool game_budget, bool privileged, const EpollPtr &epoll) {
    constexpr int game_pool_first = 2000;
    constexpr int non_game_pool_first = 2128;
    constexpr int pool_size = 128;
    const int pool_first = game_budget ? game_pool_first : non_game_pool_first;
    const int pool_last = pool_first + pool_size - 1;

    int id = -1;
    with_process_net_states(emuenv, primary_pid, [&](const auto &network_states) {
        std::array<bool, game_pool_first + 2 * pool_size> used{};
        int owner_epoll_count = 0;
        for (const auto &[pid, net] : network_states) {
            for (const auto &[epoll_id, _] : net->epolls) {
                if (epoll_id >= 0 && static_cast<size_t>(epoll_id) < used.size())
                    used[epoll_id] = true;
                if (pid == owner_pid)
                    ++owner_epoll_count;
            }
        }

        if (!game_budget && !privileged && owner_epoll_count >= 16)
            return;

        const int cursor = owner_net.next_epoll_id >= pool_first && owner_net.next_epoll_id <= pool_last
            ? owner_net.next_epoll_id
            : pool_first;
        for (int offset = 0; offset < pool_size; ++offset) {
            const int candidate = pool_first + (cursor - pool_first + offset) % pool_size;
            if (used[candidate])
                continue;

            owner_net.next_epoll_id = candidate == pool_last ? pool_first : candidate + 1;
            owner_net.epolls.emplace(candidate, epoll);
            id = candidate;
            return;
        }
    });

    return id;
}

static SceNetSockInfo make_sock_info(int sid, const SocketPtr &socket, int32_t process_id, int32_t flags, bool include_name) {
    SceNetSockInfo info{};
    if (include_name)
        std::copy_n(socket->name.begin(), std::min(socket->name.size(), sizeof(info.name)), info.name);
    info.pid = process_id;
    info.s = sid;
    info.socket_type = static_cast<int8_t>(socket->sce_type);
    info.state = SCE_NET_SOCKINFO_STATE_OPENED;
    info.flags = flags;

    const auto host_socket = std::dynamic_pointer_cast<PosixSocket>(socket);
    if (!host_socket)
        return info;

    info.policy = static_cast<int8_t>(host_socket->sockopt_so_tppolicy);

#ifdef _WIN32
    u_long queued_receive_bytes = 0;
    if (ioctlsocket(host_socket->sock, FIONREAD, &queued_receive_bytes) == 0)
        info.recv_queue_length = static_cast<int32_t>(std::min<u_long>(queued_receive_bytes,
            static_cast<u_long>(std::numeric_limits<int32_t>::max())));
#else
    int queued_receive_bytes = 0;
    if (ioctl(host_socket->sock, FIONREAD, &queued_receive_bytes) == 0)
        info.recv_queue_length = queued_receive_bytes;
#ifdef TIOCOUTQ
    int queued_send_bytes = 0;
    if (ioctl(host_socket->sock, TIOCOUTQ, &queued_send_bytes) == 0)
        info.send_queue_length = queued_send_bytes;
#endif
#endif

    SceNetSockaddrIn local_address{};
    unsigned int address_length = sizeof(local_address);
    if (host_socket->get_socket_address(reinterpret_cast<SceNetSockaddr *>(&local_address), &address_length) == 0) {
        info.local_adr = local_address.sin_addr;
        info.local_port = local_address.sin_port;
        info.local_vport = local_address.sin_vport;
    }

    SceNetSockaddrIn remote_address{};
    address_length = sizeof(remote_address);
    const bool has_peer = host_socket->get_peer_address(reinterpret_cast<SceNetSockaddr *>(&remote_address), &address_length) == 0;
    if (has_peer) {
        info.remote_adr = remote_address.sin_addr;
        info.remote_port = remote_address.sin_port;
        info.remote_vport = remote_address.sin_vport;
    }

    if (socket->sce_type == SCE_NET_SOCK_STREAM || socket->sce_type == SCE_NET_SOCK_STREAM_P2P) {
        int accepting_connections = 0;
        socklen_t option_length = sizeof(accepting_connections);
        if (getsockopt(host_socket->sock, SOL_SOCKET, SO_ACCEPTCONN,
                reinterpret_cast<char *>(&accepting_connections), &option_length)
                == 0
            && accepting_connections) {
            info.state = SCE_NET_SOCKINFO_STATE_LISTEN;
        } else if (has_peer) {
            info.state = SCE_NET_SOCKINFO_STATE_ESTABLISHED;
        } else if (host_socket->sce_icm_flags.load() & SCE_NETPS_SOCKET_CONNECTING) {
            info.state = SCE_NET_SOCKINFO_STATE_SYN_SENT;
        }
    }

    return info;
}

EXPORT(int, sceNetAccept, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen) {
    TRACY_FUNC(sceNetAccept, sid, addr, addrlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);

    MemState &mem = process_network_context->thread->cpu->mem;
    unsigned int address_capacity = 0;
    if (addrlen && !read_guest_value(mem, addrlen, address_capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addr && !addrlen)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (addr && address_capacity > 0 && !is_valid_addr_len(mem, addr.address(), std::min<size_t>(address_capacity, sizeof(SceNetSockaddr))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    SceNetSockaddr guest_addr{};
    unsigned int guest_addrlen = std::min<unsigned int>(address_capacity, static_cast<unsigned int>(sizeof(guest_addr)));
    int err = 0;
    auto newsock = [&] {
        ThreadHostWait host_wait(emuenv.kernel.get_thread(thread_id));
        return sock->accept(addr ? &guest_addr : nullptr, addrlen ? &guest_addrlen : nullptr, err);
    }();
    if (!newsock)
        RET_NET_ERRNO(err);

    if (addr && guest_addrlen > 0
        && !write_guest_memory(mem, addr.address(), &guest_addr,
            std::min<size_t>({ address_capacity, guest_addrlen, sizeof(guest_addr) })))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addrlen && !write_guest_memory(mem, addrlen.address(), &guest_addrlen, sizeof(guest_addrlen)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    newsock->name = sock->name;
    int id;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        id = ++process_net.next_id;
        process_net.socks.emplace(id, newsock);
    }
    return id;
}

EXPORT(int, sceNetBind, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen) {
    TRACY_FUNC(sceNetBind, sid, addr, addrlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (addr && addrlen < sizeof(SceNetSockaddrIn))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (addrlen > 0 && !addr)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (addrlen > 0 && !is_valid_addr_len(mem, addr.address(), addrlen))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> address(addrlen);
    if (addrlen > 0 && !read_guest_memory(mem, addr.address(), address.data(), address.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    RET_NET_ERRNO(sock->bind(addrlen > 0 ? reinterpret_cast<const SceNetSockaddr *>(address.data()) : nullptr, addrlen));
}

EXPORT(int, sceNetClearDnsCache) {
    TRACY_FUNC(sceNetClearDnsCache);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetConnect, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen) {
    TRACY_FUNC(sceNetConnect, sid, addr, addrlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (addr && addrlen < sizeof(SceNetSockaddrIn))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (addrlen > 0 && !addr)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (addrlen > 0 && !is_valid_addr_len(mem, addr.address(), addrlen))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> address(addrlen);
    if (addrlen > 0 && !read_guest_memory(mem, addr.address(), address.data(), address.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    SceNetSockaddrIn peer{};
    const bool trace = address.size() >= sizeof(peer);
    if (trace) {
        std::memcpy(&peer, address.data(), sizeof(peer));
        log_secondary_stream_io(thread_id, sid, "connect", peer, addrlen);
    }
    const int connected = [&] {
        ThreadHostWait host_wait(emuenv.kernel.get_thread(thread_id));
        return sock->connect(addrlen > 0 ? reinterpret_cast<const SceNetSockaddr *>(address.data()) : nullptr, addrlen);
    }();
    if (trace)
        log_secondary_stream_io(thread_id, sid, "connect", peer, addrlen, connected);
    RET_NET_ERRNO(connected);
}

EXPORT(int, sceNetDumpAbort) {
    TRACY_FUNC(sceNetDumpAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetDumpCreate) {
    TRACY_FUNC(sceNetDumpCreate);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetDumpDestroy) {
    TRACY_FUNC(sceNetDumpDestroy);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetDumpRead) {
    TRACY_FUNC(sceNetDumpRead);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetEmulationGet) {
    TRACY_FUNC(sceNetEmulationGet);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetEmulationSet) {
    TRACY_FUNC(sceNetEmulationSet);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetEpollAbort, int eid, int flags) {
    TRACY_FUNC(sceNetEpollAbort, eid, flags);
    GET_PROCESS_NET_STATE();
    if (flags & ~1)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    const auto epoll = lock_and_find(eid, process_net.epolls, emuenv.kernel.mutex);
    RET_NET_ERRNO(epoll ? epoll->abort(flags) : SCE_NET_ERROR_EBADF);
}

EXPORT(int, sceNetEpollControl, int eid, SceNetEpollControlFlag op, int id, Ptr<SceNetEpollEvent> ev) {
    TRACY_FUNC(sceNetEpollControl, eid, op, id, ev);
    GET_PROCESS_NET_STATE();
    auto epoll = lock_and_find(eid, process_net.epolls, emuenv.kernel.mutex);
    if (!epoll)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);

    bool is_descriptor = false;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        is_descriptor = process_net.descriptors.contains(id);
    }
    if (id == process_net.resolver_id || is_descriptor) {
        STUBBED("Async DNS resolve is not supported");
        return 0;
    }

    SceNetEpollEvent event{};
    SceNetEpollEvent *event_ptr = nullptr;
    if (ev && (op == SCE_NET_EPOLL_CTL_ADD || op == SCE_NET_EPOLL_CTL_MOD)) {
        MemState &mem = process_network_context->thread->cpu->mem;
        if (!read_guest_value(mem, ev, event))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        event_ptr = &event;
    }

    switch (op) {
    case SCE_NET_EPOLL_CTL_ADD: {
        const auto sock = lock_and_find(id, process_net.socks, emuenv.kernel.mutex);
        RET_NET_ERRNO(sock ? epoll->add(id, sock, event_ptr) : SCE_NET_ERROR_EBADF);
    }
    case SCE_NET_EPOLL_CTL_DEL:
        RET_NET_ERRNO(epoll->del(id));
    case SCE_NET_EPOLL_CTL_MOD:
        RET_NET_ERRNO(epoll->mod(id, event_ptr));
    default:
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    }
}

EXPORT(int, sceNetEpollCreate, Ptr<const char> name, int flags) {
    TRACY_FUNC(sceNetEpollCreate, name, flags);
    GET_PROCESS_NET_STATE();
    if (!name || flags != 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    MemState &mem = process_network_context->thread->cpu->mem;
    std::string socket_name;
    if (!read_guest_string(mem, name, 256, socket_name))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_process_id)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    const auto identity = emuenv.kernel.get_process_identity(process_network_context->thread->cpu->mem);
    const bool privileged = identity && (has_process_capability(*identity, 1) || has_process_capability(*identity, 3));
    auto epoll = std::make_shared<Epoll>();
    epoll->name.assign(socket_name.begin(), socket_name.begin() + std::min(socket_name.size(), sizeof(SceNetSockInfo::name) - 1));
    const auto primary_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    const SceUID primary_pid = primary_identity ? primary_identity->pid : *caller_process_id;
    const int id = create_global_epoll(emuenv, primary_pid, *caller_process_id, process_net,
        identity && identity->is_game_budget(), privileged, epoll);
    if (id < 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EMFILE);
    return id;
}

EXPORT(int, sceNetEpollDestroy, int eid) {
    TRACY_FUNC(sceNetEpollDestroy, eid);
    GET_PROCESS_NET_STATE();
    bool erased;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        erased = process_net.epolls.erase(eid) != 0;
    }
    // Error reporting accesses thread TLS and takes kernel.mutex again.
    RET_NET_ERRNO(erased ? 0 : SCE_NET_ERROR_EBADF);
}

EXPORT(int, sceNetEpollWait, int eid, Ptr<SceNetEpollEvent> events, int maxevents, int timeout) {
    TRACY_FUNC(sceNetEpollWait, eid, events, maxevents, timeout);
    GET_PROCESS_NET_STATE();
    auto epoll = lock_and_find(eid, process_net.epolls, emuenv.kernel.mutex);
    if (!epoll)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (maxevents < 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    const size_t event_bytes = static_cast<size_t>(maxevents) * sizeof(SceNetEpollEvent);
    if (event_bytes > std::numeric_limits<uint32_t>::max())
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (maxevents > 0 && (!events || !is_valid_addr_len(mem, events.address(), static_cast<uint32_t>(event_bytes))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<SceNetEpollEvent> guest_events(static_cast<size_t>(maxevents));
    const int result = [&] {
        ThreadHostWait host_wait(process_network_context->thread);
        return epoll->wait(guest_events.data(), maxevents, timeout);
    }();
    if (result > 0 && !write_guest_memory(mem, events.address(), guest_events.data(), static_cast<size_t>(result) * sizeof(SceNetEpollEvent)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    RET_NET_ERRNO(result);
}

EXPORT(int, sceNetEpollWaitCB) {
    TRACY_FUNC(sceNetEpollWaitCB);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<int>, sceNetErrnoLoc) {
    TRACY_FUNC(sceNetErrnoLoc);
    // TLS id was taken from disasm source
    auto addr = emuenv.kernel.get_thread_tls_addr(thread_id, TLS_NET_ERRNO);
    return addr.cast<int>();
}

EXPORT(int, sceNetEtherNtostr, Ptr<SceNetEtherAddr> n, Ptr<char> str, unsigned int len) {
    TRACY_FUNC(sceNetEtherNtostr, n, str, len);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);

    if (!n || !str || len <= 0x11)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    MemState &mem = process_network_context->thread->cpu->mem;
    SceNetEtherAddr address{};
    if (!read_guest_value(mem, n, address))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::array<char, 18> formatted{};
    snprintf(formatted.data(), formatted.size(), "%02x:%02x:%02x:%02x:%02x:%02x",
        address.data[0], address.data[1], address.data[2], address.data[3], address.data[4], address.data[5]);
    if (!write_guest_memory(mem, str.address(), formatted.data(), formatted.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return 0;
}

EXPORT(int, sceNetEtherStrton, Ptr<const char> str, Ptr<SceNetEtherAddr> n) {
    TRACY_FUNC(sceNetEtherStrton, str, n);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);

    if (!str || !n)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    MemState &mem = process_network_context->thread->cpu->mem;
    std::string source;
    if (!read_guest_string(mem, str, 18, source))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    SceNetEtherAddr address{};
    if (!read_guest_value(mem, n, address))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    sscanf(source.c_str(), "%02hhx:%02hhx:%02hhx:%02hhx:%02hhx:%02hhx",
        &address.data[0], &address.data[1], &address.data[2], &address.data[3], &address.data[4], &address.data[5]);
    if (!write_guest_memory(mem, n.address(), &address, sizeof(address)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    return 0;
}

EXPORT(int, sceNetGetMacAddress, Ptr<SceNetEtherAddr> addr, int flags) {
    TRACY_FUNC(sceNetGetMacAddress, addr, flags);
    if (!addr) {
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    }
    GET_PROCESS_NET_STATE();
    MemState &mem = process_network_context->thread->cpu->mem;
    const auto selected_addr = net_utils::get_selected_assigned_addr(emuenv.cfg.adhoc_addr);
    SceNetEtherAddr address{};
#ifdef _WIN32
    IP_ADAPTER_INFO AdapterInfo[16];
    DWORD dwBufLen = sizeof(AdapterInfo);
    if (GetAdaptersInfo(AdapterInfo, &dwBufLen) != ERROR_SUCCESS)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    for (auto adapter = AdapterInfo; adapter != nullptr; adapter = adapter->Next) {
        for (auto ip = &adapter->IpAddressList; ip != nullptr; ip = ip->Next) {
            if ((selected_addr.addr == ip->IpAddress.String) && (adapter->AddressLength == sizeof(address.data))) {
                memcpy(address.data, adapter->Address, sizeof(address.data));
                if (!write_guest_memory(mem, addr.address(), &address, sizeof(address)))
                    RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
                return 0;
            }
        }
    }
    RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
#elif defined(__unix__)
    struct ifreq ifr{};

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock == -1) {
        LOG_ERROR("Failed to open socket");
        assert(false);
        return RET_ERROR(SCE_NET_ERROR_ENOTSOCK);
    };

    struct SocketGuard {
        int fd;
        ~SocketGuard() {
            close(fd);
        }
    } socket_guard{ sock };

    if (selected_addr.name.empty() || selected_addr.name.size() >= sizeof(ifr.ifr_name))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    memcpy(ifr.ifr_name, selected_addr.name.c_str(), selected_addr.name.size() + 1);

    if (ioctl(sock, SIOCGIFFLAGS, &ifr) == -1) {
        LOG_ERROR("Failed to fetch flags from socket {}, name={}", sock, ifr.ifr_name);
        assert(false);
        return RET_ERROR(SCE_NET_ERROR_EINTERNAL);
    }

    if (ifr.ifr_flags & IFF_LOOPBACK)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (ioctl(sock, SIOCGIFHWADDR, &ifr) == -1)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    memcpy(address.data, ifr.ifr_hwaddr.sa_data, sizeof(address.data));
#elif defined(__APPLE__)
    char hint[IFNAMSIZ] = {};
    if (selected_addr.name.rfind("en", 0) != 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    strncpy(hint, selected_addr.name.c_str(), sizeof(hint) - 1);

    if (!get_mac_address(hint, address.data))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
#else
    return UNIMPLEMENTED();
#endif
    if (!write_guest_memory(mem, addr.address(), &address, sizeof(address)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return 0;
}

EXPORT(int, sceNetGetSockIdInfo) {
    TRACY_FUNC(sceNetGetSockIdInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetGetStatisticsInfo) {
    TRACY_FUNC(sceNetGetStatisticsInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetGetSockInfo, int sid, Ptr<SceNetSockInfo> info, int capacity, int flags) {
    TRACY_FUNC(sceNetGetSockInfo, sid, info, capacity, flags);
    GET_PROCESS_NET_STATE();
    constexpr int include_other_owners_flag = 0x01;
    constexpr int include_name_flag = 0x02;
    constexpr int include_epoll_flag = 0x20;
    if (capacity < 0 || (flags & ~0x23) != 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    MemState &mem = process_network_context->thread->cpu->mem;
    if (info && capacity > 0) {
        const auto record_capacity = static_cast<size_t>(capacity);
        if (record_capacity > std::numeric_limits<size_t>::max() / sizeof(SceNetSockInfo))
            RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
        if (!is_valid_addr_len(mem, info.address(), record_capacity * sizeof(SceNetSockInfo)))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    }

    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_process_id)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    const auto caller_identity = emuenv.kernel.get_process_identity(process_network_context->thread->cpu->mem);
    const bool can_inspect_other_owners = caller_identity
        && (has_process_capability(*caller_identity, 1) || has_process_capability(*caller_identity, 3));
    const bool include_other_owners = (flags & include_other_owners_flag) && can_inspect_other_owners;
    const bool include_name = (flags & include_name_flag) != 0;
    const auto primary_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    const SceUID primary_pid = primary_identity ? primary_identity->pid : *caller_process_id;

    struct SocketRecord {
        int id;
        SceUID pid;
        SocketPtr socket;
    };
    struct EpollRecord {
        int id;
        SceUID pid;
        std::string name;
    };
    std::vector<SocketRecord> sockets;
    std::vector<EpollRecord> epolls;
    bool socket_found = sid < 0;
    with_process_net_states(emuenv, primary_pid, [&](const auto &network_states) {
        for (const auto &[owner_pid, net] : network_states) {
            if (owner_pid == *caller_process_id || include_other_owners) {
                if (sid >= 0) {
                    const auto socket = net->socks.find(sid);
                    if (socket != net->socks.end()) {
                        sockets.push_back({ socket->first, owner_pid, socket->second });
                        socket_found = true;
                    }
                } else {
                    for (const auto &[socket_id, socket] : net->socks)
                        sockets.push_back({ socket_id, owner_pid, socket });
                }
            }
            if (sid < 0 && (flags & include_epoll_flag)) {
                for (const auto &[epoll_id, epoll] : net->epolls)
                    epolls.push_back({ epoll_id, owner_pid, epoll->name });
            }
        }
    });
    if (!socket_found)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);

    std::vector<SceNetSockInfo> records;
    if (info)
        records.reserve(std::min(static_cast<size_t>(capacity), sockets.size() + epolls.size()));

    int returned_count = 0;
    const auto append_socket_record = [&](const SocketRecord &socket_record) {
        if (!info) {
            ++returned_count;
        } else if (returned_count < capacity) {
            const int32_t record_flags = socket_record.pid == *caller_process_id
                ? SCE_NET_SOCKINFO_F_SELF
                : SCE_NET_SOCKINFO_F_OTHERS;
            records.push_back(make_sock_info(socket_record.id, socket_record.socket, socket_record.pid,
                record_flags, include_name));
            ++returned_count;
        }
    };

    for (const auto &socket : sockets)
        append_socket_record(socket);

    for (const auto &epoll : epolls) {
        if (!info) {
            ++returned_count;
        } else if (returned_count < capacity) {
            SceNetSockInfo record{};
            if (include_name)
                std::copy_n(epoll.name.begin(), std::min(epoll.name.size(), sizeof(record.name)), record.name);
            record.pid = epoll.pid;
            record.s = epoll.id;
            record.socket_type = 11;
            record.state = SCE_NET_SOCKINFO_STATE_OPENED;
            record.flags = epoll.pid == *caller_process_id
                ? SCE_NET_SOCKINFO_F_SELF
                : SCE_NET_SOCKINFO_F_OTHERS;
            records.push_back(record);
            ++returned_count;
        }
    }

    if (info && !records.empty()
        && !write_guest_memory(mem, info.address(), records.data(), records.size() * sizeof(SceNetSockInfo)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return returned_count;
}

EXPORT(int, sceNetGetpeername, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen) {
    TRACY_FUNC(sceNetGetpeername, sid, addr, addrlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    unsigned int address_capacity = 0;
    if (addrlen && !read_guest_value(mem, addrlen, address_capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addr && !addrlen)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (addr && address_capacity > 0 && !is_valid_addr_len(mem, addr.address(), std::min<size_t>(address_capacity, sizeof(SceNetSockaddr))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    SceNetSockaddr guest_addr{};
    unsigned int guest_addrlen = std::min<unsigned int>(address_capacity, sizeof(guest_addr));
    const int result = sock->get_peer_address(addr ? &guest_addr : nullptr, addrlen ? &guest_addrlen : nullptr);
    if (result < 0)
        RET_NET_ERRNO(result);
    if (addr && address_capacity > 0 && !write_guest_memory(mem, addr.address(), &guest_addr, std::min<size_t>({ address_capacity, guest_addrlen, sizeof(guest_addr) })))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addrlen && !write_guest_memory(mem, addrlen.address(), &guest_addrlen, sizeof(guest_addrlen)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    RET_NET_ERRNO(result);
}

EXPORT(int, sceNetGetsockname, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen) {
    TRACY_FUNC(sceNetGetsockname, sid, addr, addrlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    unsigned int address_capacity = 0;
    if (addrlen && !read_guest_value(mem, addrlen, address_capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addr && !addrlen)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (addr && address_capacity > 0 && !is_valid_addr_len(mem, addr.address(), std::min<size_t>(address_capacity, sizeof(SceNetSockaddr))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    SceNetSockaddr guest_addr{};
    unsigned int guest_addrlen = std::min<unsigned int>(address_capacity, sizeof(guest_addr));
    const int result = sock->get_socket_address(addr ? &guest_addr : nullptr, addrlen ? &guest_addrlen : nullptr);
    if (result < 0)
        RET_NET_ERRNO(result);
    if (addr && address_capacity > 0 && !write_guest_memory(mem, addr.address(), &guest_addr, std::min<size_t>({ address_capacity, guest_addrlen, sizeof(guest_addr) })))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (addrlen && !write_guest_memory(mem, addrlen.address(), &guest_addrlen, sizeof(guest_addrlen)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    RET_NET_ERRNO(result);
}

EXPORT(int, sceNetGetsockopt, int sid, int level, int optname, Ptr<void> optval, Ptr<unsigned int> optlen) {
    TRACY_FUNC(sceNetGetsockopt, sid, level, optname, optval, optlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (!optlen)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    unsigned int capacity = 0;
    if (!read_guest_value(mem, optlen, capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (optval && capacity > 0 && !is_valid_addr_len(mem, optval.address(), capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> value(optval ? capacity : 0);
    unsigned int result_length = capacity;
    const int result = sock->get_socket_options(level, optname,
        optval ? value.data() : nullptr, &result_length);
    if (result >= 0) {
        if (optval && result_length > 0
            && !write_guest_memory(mem, optval.address(), value.data(), std::min<size_t>(capacity, result_length)))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        if (!write_guest_memory(mem, optlen.address(), &result_length, sizeof(result_length)))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    }
    LOG_INFO_IF(log_socket_options || result != 0, "sceNetGetsockopt sid={} level={} optname={} result={}",
        sid, log_hex(level), log_hex(optname), log_hex(result));
    RET_NET_ERRNO(result);
}

EXPORT(SceUInt32, sceNetHtonl, SceUInt32 n) {
    TRACY_FUNC(sceNetHtonl, n);
    return htonl(n);
}

EXPORT(SceUInt64, sceNetHtonll, SceUInt64 n) {
    TRACY_FUNC(sceNetHtonll, n);
    return HTONLL(n);
}

EXPORT(SceUInt16, sceNetHtons, SceUInt16 n) {
    TRACY_FUNC(sceNetHtons, n);
    return htons(n);
}

EXPORT(Ptr<const char>, sceNetInetNtop, int af, Ptr<const void> src, Ptr<char> dst, unsigned int size) {
    TRACY_FUNC(sceNetInetNtop, af, src, dst, size);
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    const auto return_error = [&](int error) -> Ptr<const char> {
        ret_net_errno(emuenv, thread_id, error);
        return {};
    };
    if (!process_network_context)
        return return_error(process_network_context.error());
    MemState &mem = process_network_context->thread->cpu->mem;
    if (!src || !dst || size == 0)
        return return_error(SCE_NET_ERROR_EINVAL);
    const size_t source_size = af == AF_INET ? sizeof(in_addr) : af == AF_INET6 ? sizeof(in6_addr)
                                                                                : 0;
    if (source_size == 0)
        return return_error(SCE_NET_ERROR_EAFNOSUPPORT);
    std::array<uint8_t, sizeof(in6_addr)> source{};
    if (!read_guest_memory(mem, src.address(), source.data(), source_size)
        || !is_valid_addr_len(mem, dst.address(), size))
        return return_error(SCE_NET_ERROR_EFAULT);
    std::vector<char> destination(size);
#ifdef _WIN32
    const char *res = InetNtop(af, source.data(), destination.data(), size);
#else
    const char *res = inet_ntop(af, source.data(), destination.data(), size);
#endif
    if (res == nullptr) {
        return return_error(SCE_NET_ERROR_EAFNOSUPPORT);
    }
    const size_t output_size = std::strlen(destination.data()) + 1;
    if (!write_guest_memory(mem, dst.address(), destination.data(), output_size))
        return return_error(SCE_NET_ERROR_EFAULT);
    return dst.cast<const char>();
}

EXPORT(int, sceNetInetPton, int af, Ptr<const char> src, Ptr<void> dst) {
    TRACY_FUNC(sceNetInetPton, af, src, dst);

    if (af != SCE_NET_AF_INET)
        RET_NET_ERRNO(SCE_NET_ERROR_EAFNOSUPPORT);
    GET_PROCESS_NET_STATE();
    MemState &mem = process_network_context->thread->cpu->mem;
    if (!src || !dst)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    std::string source;
    if (!read_guest_string(mem, src, INET_ADDRSTRLEN, source))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    in_addr destination{};

#ifdef _WIN32
    int res = InetPton(af, source.c_str(), &destination);
#else
    int res = inet_pton(af, source.c_str(), &destination);
#endif

    if (res == 1 && !write_guest_memory(mem, dst.address(), &destination, sizeof(destination)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    RET_NET_ERRNO(res == 0 ? SCE_NET_ERROR_EINVAL : PosixSocket::translate_return_value(res));
}

EXPORT(int, sceNetInit, Ptr<SceNetInitParam> param) {
    TRACY_FUNC(sceNetInit, param);
    GET_PROCESS_NET_STATE();
    if (process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_EBUSY);

    MemState &mem = process_network_context->thread->cpu->mem;
    SceNetInitParam parameters{};
    if (!param || !read_guest_value(mem, param, parameters)) {
        LOG_ERROR("sceNetInit rejected a null parameter block");
        RET_NET_ERRNO(param ? SCE_NET_ERROR_EFAULT : SCE_NET_ERROR_EINVAL);
    }
    if (!parameters.memory.address() || parameters.size < 0x4000 || parameters.flags != 0) {
        LOG_ERROR("sceNetInit rejected parameters: memory={}, size={}, flags={}",
            log_hex(parameters.memory.address()), parameters.size, log_hex(parameters.flags));
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    }

#ifdef _WIN32
    WORD versionWanted = MAKEWORD(2, 2);
    WSADATA wsaData;
    WSAStartup(versionWanted, &wsaData);
#endif
    process_net.state = 0;
    process_net.inited = true;
    process_net.resolver_id = ++process_net.next_id;
    process_net.host_link_up = net_utils::get_selected_assigned_addr(emuenv.cfg.adhoc_addr).link_up;
    net_utils::init_address(emuenv.cfg.adhoc_addr, process_net.netAddr, process_net.broadcastAddr, process_net.netMask);
    process_net.current_addr_index = emuenv.cfg.adhoc_addr;
    process_net.guest_interface_address_configured = process_net.netAddr != 0 && process_net.netAddr != 0xFFFFFFFF;
    process_net.refresh_connection_state(true);
    return 0;
}

EXPORT(int, sceNetListen, int sid, int backlog) {
    TRACY_FUNC(sceNetListen, sid, backlog);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock) {
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    }
    RET_NET_ERRNO(sock->listen(backlog));
}

EXPORT(SceUInt32, sceNetNtohl, SceUInt32 n) {
    TRACY_FUNC(sceNetNtohl, n);
    return ntohl(n);
}

EXPORT(SceUInt64, sceNetNtohll, SceUInt64 n) {
    TRACY_FUNC(sceNetNtohll, n);
    return NTOHLL(n);
}

EXPORT(SceUInt16, sceNetNtohs, SceUInt16 n) {
    TRACY_FUNC(sceNetNtohs, n);
    return ntohs(n);
}

EXPORT(int, sceNetRecv, int sid, Ptr<void> buf, unsigned int len, int flags) {
    TRACY_FUNC(sceNetRecv, sid, buf, len, flags);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (len > 0 && !buf)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (buf && len > 0 && !is_valid_addr_len(mem, buf.address(), len))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> guest_buffer(len);
    SceNetSockaddrIn peer{};
    const bool trace = get_secondary_stream_peer(emuenv, mem, *sock, peer);
    if (trace)
        log_secondary_stream_io(thread_id, sid, "recv", peer, len);
    const int received = [&] {
        ThreadHostWait host_wait(process_network_context->thread);
        return sock->recv_packet(guest_buffer.data(), len, flags, nullptr, 0);
    }();
    if (trace)
        log_secondary_stream_io(thread_id, sid, "recv", peer, len, received);
    if (received > 0 && !write_guest_memory(mem, buf.address(), guest_buffer.data(), static_cast<size_t>(received)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (received >= 0)
        process_net.record_interface_receive(received, is_packet_socket(*sock));
    RET_NET_ERRNO(received);
}

EXPORT(int, sceNetRecvfrom, int sid, Ptr<void> buf, unsigned int len, int flags, Ptr<SceNetSockaddr> from, Ptr<unsigned int> fromlen) {
    TRACY_FUNC(sceNetRecvfrom, sid, buf, len, flags, from, fromlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (len > 0 && !buf)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (buf && len > 0 && !is_valid_addr_len(mem, buf.address(), len))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    unsigned int address_capacity = 0;
    if (fromlen && !read_guest_value(mem, fromlen, address_capacity))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (from && !fromlen)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (from && address_capacity > 0 && !is_valid_addr_len(mem, from.address(), std::min<size_t>(address_capacity, sizeof(SceNetSockaddr))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> guest_buffer(len);
    SceNetSockaddrIn peer{};
    const bool trace = get_secondary_stream_peer(emuenv, mem, *sock, peer);
    if (trace)
        log_secondary_stream_io(thread_id, sid, "recvfrom", peer, len);
    SceNetSockaddr source{};
    unsigned int source_length = std::min<unsigned int>(address_capacity, sizeof(source));
    const int received = [&] {
        ThreadHostWait host_wait(process_network_context->thread);
        return sock->recv_packet(guest_buffer.data(), len, flags, from ? &source : nullptr, fromlen ? &source_length : nullptr);
    }();
    if (trace)
        log_secondary_stream_io(thread_id, sid, "recvfrom", peer, len, received);
    if (received > 0 && !write_guest_memory(mem, buf.address(), guest_buffer.data(), static_cast<size_t>(received)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (received >= 0 && from && source_length > 0
        && !write_guest_memory(mem, from.address(), &source, std::min<size_t>({ address_capacity, source_length, sizeof(source) })))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (received >= 0 && fromlen && !write_guest_memory(mem, fromlen.address(), &source_length, sizeof(source_length)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (received >= 0)
        process_net.record_interface_receive(received, is_packet_socket(*sock));
    RET_NET_ERRNO(received);
}

EXPORT(int, sceNetRecvmsg, int sid, Ptr<SceNetMsghdr> msg, int flags) {
    TRACY_FUNC(sceNetRecvmsg, sid, msg, flags);
    GET_PROCESS_NET_STATE();
    MemState &mem = process_network_context->thread->cpu->mem;
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    SceNetMsghdr message{};
    if (!read_guest_value(mem, msg, message))
        RET_NET_ERRNO(msg ? SCE_NET_ERROR_EFAULT : SCE_NET_ERROR_EINVAL);
    if (message.msg_iovlen < 0 || (message.msg_iovlen > 0 && !message.msg_iov))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    const size_t iov_bytes = static_cast<size_t>(message.msg_iovlen) * sizeof(SceNetIovec);
    if (iov_bytes > std::numeric_limits<uint32_t>::max())
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (message.msg_iovlen > 0 && !is_valid_addr_len(mem, message.msg_iov.address(), static_cast<uint32_t>(iov_bytes)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<SceNetIovec> iov(static_cast<size_t>(message.msg_iovlen));
    if (!iov.empty() && !read_guest_memory(mem, message.msg_iov.address(), iov.data(), iov_bytes))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    size_t total_len = 0;
    for (const auto &entry : iov) {
        if (entry.iov_len > std::numeric_limits<unsigned int>::max() - total_len)
            RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
        if (entry.iov_len > 0 && !entry.iov_base)
            RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
        if (entry.iov_len > 0 && !is_valid_addr_len(mem, entry.iov_base.address(), entry.iov_len))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        total_len += entry.iov_len;
    }

    if (message.msg_name && message.msg_namelen > 0
        && !is_valid_addr_len(mem, message.msg_name.address(), std::min<size_t>(message.msg_namelen, sizeof(SceNetSockaddr))))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> buf(total_len);
    int received = 0;
    SceNetSockaddr source{};
    unsigned int source_length = std::min<unsigned int>(message.msg_namelen, sizeof(source));
    {
        ThreadHostWait host_wait(emuenv.kernel.get_thread(thread_id));
        received = sock->recv_packet(buf.data(), static_cast<unsigned int>(total_len), flags,
            message.msg_name ? &source : nullptr, message.msg_name ? &source_length : nullptr);
    }
    if (received < 0)
        RET_NET_ERRNO(received);
    process_net.record_interface_receive(received, is_packet_socket(*sock));

    size_t copied = 0;
    for (const auto &entry : iov) {
        if (copied >= static_cast<size_t>(received))
            break;
        const size_t copy_len = std::min<size_t>(entry.iov_len, static_cast<size_t>(received) - copied);
        if (copy_len > 0 && !write_guest_memory(mem, entry.iov_base.address(), buf.data() + copied, copy_len))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        copied += copy_len;
    }
    if (message.msg_name && source_length > 0
        && !write_guest_memory(mem, message.msg_name.address(), &source, std::min<size_t>(message.msg_namelen, source_length)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    message.msg_namelen = source_length;
    if (!write_guest_memory(mem, msg.address(), &message, sizeof(message)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return received;
}

EXPORT(int, sceNetResolverAbort) {
    TRACY_FUNC(sceNetResolverAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetResolverCreate, Ptr<const char> name, Ptr<void> param, int flags) {
    TRACY_FUNC(sceNetResolverCreate, name, param, flags);
    GET_PROCESS_NET_STATE();
    STUBBED("Fake id");
    return process_net.resolver_id;
}

EXPORT(int, sceNetResolverDestroy, int rid) {
    TRACY_FUNC(sceNetResolverDestroy, rid);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);
    if (rid != process_net.resolver_id)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    return 0;
}

EXPORT(int, sceNetResolverGetError) {
    TRACY_FUNC(sceNetResolverGetError);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetResolverStartAton, int rid, Ptr<const SceNetInAddr> addr, Ptr<char> hostname, int len, int timeout, int retry, int flags) {
    TRACY_FUNC(sceNetResolverStartAton, rid, addr, hostname, len, timeout, retry, flags);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);
    if (rid != process_net.resolver_id)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (!addr || !hostname || len <= 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    SceNetInAddr address{};
    if (!read_guest_value(mem, addr, address) || !is_valid_addr_len(mem, hostname.address(), static_cast<size_t>(len)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    const auto *resolved = gethostbyaddr(reinterpret_cast<const char *>(&address.s_addr), sizeof(address.s_addr), AF_INET);
    if (!resolved || !resolved->h_name)
        RET_NET_ERRNO(SCE_NET_ERROR_RESOLVER_ENOHOST);

    const size_t hostname_length = std::strlen(resolved->h_name);
    if (hostname_length >= static_cast<size_t>(len))
        RET_NET_ERRNO(SCE_NET_ERROR_RESOLVER_ENOSPACE);
    if (!write_guest_memory(mem, hostname.address(), resolved->h_name, hostname_length + 1))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return 0;
}

EXPORT(int, sceNetResolverStartNtoa, int rid, Ptr<const char> hostname, Ptr<SceNetInAddr> addr, int timeout, int retry, int flags) {
    TRACY_FUNC(sceNetResolverStartNtoa, rid, hostname, addr, timeout, retry, flags);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited)
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);
    if (rid != process_net.resolver_id)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (!hostname || !addr)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    std::string hostname_value;
    if (!read_guest_string(mem, hostname, 256, hostname_value))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    const auto *resolved = gethostbyname(hostname_value.c_str());
    if (!resolved || resolved->h_addrtype != AF_INET || resolved->h_length != sizeof(SceNetInAddr::s_addr)
        || !resolved->h_addr_list || !resolved->h_addr_list[0]) {
        const SceNetInAddr empty_address{};
        if (!write_guest_memory(mem, addr.address(), &empty_address, sizeof(empty_address)))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        RET_NET_ERRNO(SCE_NET_ERROR_RESOLVER_ENOHOST);
    }
    SceNetInAddr address{};
    std::memcpy(&address.s_addr, resolved->h_addr_list[0], sizeof(address.s_addr));
    if (!write_guest_memory(mem, addr.address(), &address, sizeof(address)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    return 0;
}

EXPORT(int, sceNetSend, int sid, Ptr<const void> msg, unsigned int len, int flags) {
    TRACY_FUNC(sceNetSend, sid, msg, len, flags);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (len > 0 && !msg)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (len > 0 && !is_valid_addr_len(mem, msg.address(), len))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> guest_buffer(len);
    if (len > 0 && !read_guest_memory(mem, msg.address(), guest_buffer.data(), guest_buffer.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    SceNetSockaddrIn peer{};
    const bool trace = get_secondary_stream_peer(emuenv, mem, *sock, peer);
    if (trace)
        log_secondary_stream_io(thread_id, sid, "send", peer, len);
    const int sent = sock->send_packet(guest_buffer.data(), len, flags, nullptr, 0);
    if (trace)
        log_secondary_stream_io(thread_id, sid, "send", peer, len, sent);
    if (sent >= 0)
        process_net.record_interface_transmit(sent, is_packet_socket(*sock));
    RET_NET_ERRNO(sent);
}

EXPORT(int, sceNetSendmsg, int sid, Ptr<const SceNetMsghdr> msg, int flags) {
    TRACY_FUNC(sceNetSendmsg, sid, msg, flags);

    GET_PROCESS_NET_STATE();
    MemState &mem = process_network_context->thread->cpu->mem;
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);

    SceNetMsghdr message{};
    if (!read_guest_value(mem, msg, message))
        RET_NET_ERRNO(msg ? SCE_NET_ERROR_EFAULT : SCE_NET_ERROR_EINVAL);
    if (message.msg_iovlen < 0 || (message.msg_iovlen > 0 && !message.msg_iov))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (!message.msg_name && message.msg_namelen != 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (message.msg_namelen > sizeof(SceNetSockaddr))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (message.msg_name && message.msg_namelen > 0
        && !is_valid_addr_len(mem, message.msg_name.address(), message.msg_namelen))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    const size_t iov_bytes = static_cast<size_t>(message.msg_iovlen) * sizeof(SceNetIovec);
    if (iov_bytes > std::numeric_limits<uint32_t>::max())
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (message.msg_iovlen > 0 && !is_valid_addr_len(mem, message.msg_iov.address(), static_cast<uint32_t>(iov_bytes)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<SceNetIovec> iov(static_cast<size_t>(message.msg_iovlen));
    if (!iov.empty() && !read_guest_memory(mem, message.msg_iov.address(), iov.data(), iov_bytes))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    size_t total_len = 0;
    for (const auto &entry : iov) {
        if (entry.iov_len > std::numeric_limits<unsigned int>::max() - total_len)
            RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
        if (entry.iov_len > 0 && (!entry.iov_base || !is_valid_addr_len(mem, entry.iov_base.address(), entry.iov_len)))
            RET_NET_ERRNO(entry.iov_base ? SCE_NET_ERROR_EFAULT : SCE_NET_ERROR_EINVAL);
        total_len += entry.iov_len;
    }

    std::vector<uint8_t> buf(total_len);
    size_t copied = 0;
    for (const auto &entry : iov) {
        if (entry.iov_len > 0 && !read_guest_memory(mem, entry.iov_base.address(), buf.data() + copied, entry.iov_len))
            RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
        copied += entry.iov_len;
    }

    SceNetSockaddr destination{};
    if (message.msg_name && message.msg_namelen > 0
        && !read_guest_memory(mem, message.msg_name.address(), &destination, message.msg_namelen))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    const int sent = sock->send_packet(buf.data(), static_cast<unsigned int>(total_len), flags,
        message.msg_name ? &destination : nullptr, message.msg_namelen);
    if (sent >= 0)
        process_net.record_interface_transmit(sent, is_packet_socket(*sock));
    RET_NET_ERRNO(sent);
}

EXPORT(int, sceNetSendto, int sid, Ptr<const void> msg, unsigned int len, int flags, Ptr<const SceNetSockaddr> to, unsigned int tolen) {
    TRACY_FUNC(sceNetSendto, sid, msg, len, flags, to, tolen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);

    if (len > 0 && !msg)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    if (!to && tolen != 0)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    MemState &mem = process_network_context->thread->cpu->mem;
    if (len > 0 && !is_valid_addr_len(mem, msg.address(), len))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> guest_buffer(len);
    if (len > 0 && !read_guest_memory(mem, msg.address(), guest_buffer.data(), guest_buffer.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    if (!to) {
        SceNetSockaddrIn peer{};
        const bool trace = get_secondary_stream_peer(emuenv, mem, *sock, peer);
        if (trace)
            log_secondary_stream_io(thread_id, sid, "sendto", peer, len);
        const int sent = sock->send_packet(guest_buffer.data(), len, flags, nullptr, 0);
        if (trace)
            log_secondary_stream_io(thread_id, sid, "sendto", peer, len, sent);
        if (sent >= 0)
            process_net.record_interface_transmit(sent, is_packet_socket(*sock));
        RET_NET_ERRNO(sent);
    }
    if (tolen != sizeof(SceNetSockaddrIn))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    SceNetSockaddrIn to_in{};
    if (!read_guest_memory(mem, to.address(), &to_in, sizeof(to_in)))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (!sock->sockopt_so_onesbcast && to_in.sin_addr.s_addr == INADDR_BROADCAST)
        to_in.sin_addr.s_addr = process_net.broadcastAddr;

    const int sent = sock->send_packet(guest_buffer.data(), len, flags,
        reinterpret_cast<const SceNetSockaddr *>(&to_in), tolen);
    if (sent >= 0)
        process_net.record_interface_transmit(sent, is_packet_socket(*sock));
    RET_NET_ERRNO(sent);
}

EXPORT(int, sceNetSetDnsInfo) {
    TRACY_FUNC(sceNetSetDnsInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetSetsockopt, int sid, SceNetProtocol level, SceNetSocketOption optname, Ptr<const void> optval, unsigned int optlen) {
    TRACY_FUNC(sceNetSetsockopt, sid, level, optname, optval, optlen);
    LOG_INFO_IF(log_socket_options, "sceNetSetsockopt called sid={} level={} optname={} optlen={}",
        sid, log_hex(static_cast<int>(level)), log_hex(static_cast<int>(optname)), optlen);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);
    if (!sock)
        RET_NET_ERRNO(SCE_NET_ERROR_EBADF);
    if (optlen > 0 && !optval)
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);
    MemState &mem = process_network_context->thread->cpu->mem;
    if (optlen > 0 && !is_valid_addr_len(mem, optval.address(), optlen))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    std::vector<uint8_t> value(optlen);
    if (optlen > 0 && !read_guest_memory(mem, optval.address(), value.data(), value.size()))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);

    int result = SCE_NET_ERROR_EBADF;
    const auto host_socket = std::dynamic_pointer_cast<PosixSocket>(sock);
    const void *option_value = optlen > 0 ? value.data() : nullptr;
    if (host_socket && level == SCE_NET_IPPROTO_IP && optname == SCE_NET_IP_MULTICAST_IF && optval && optlen >= sizeof(uint32_t)) {
        uint32_t guest_value = 0;
        std::memcpy(&guest_value, value.data(), sizeof(guest_value));
        const uint32_t guest_index = ntohl(guest_value);
        if (guest_index != 0 && (guest_index >> 24) == 0) {
            uint32_t host_address = 0;
            if (guest_index == NETPS_INTERFACE_INDEX_LOOPBACK) {
                host_address = htonl(INADDR_LOOPBACK);
            } else if (guest_index == NETPS_INTERFACE_INDEX_ETHERNET || guest_index == NETPS_INTERFACE_INDEX_WIFI) {
                const auto addresses = net_utils::get_all_assigned_addrs();
                const auto interfaces = net_utils::get_guest_interface_addresses(addresses,
                    emuenv.cfg.ethernet_addr, emuenv.cfg.wifi_addr, emuenv.cfg.current_config.pstv_mode, emuenv.cfg.dolce_addr);
                const auto &selected = interfaces[guest_index == NETPS_INTERFACE_INDEX_ETHERNET ? 0 : 1];
                if (!selected || !selected->link_up || inet_pton(AF_INET, selected->addr.c_str(), &host_address) != 1 || host_address == 0) {
                    LOG_WARN("sceNetSetsockopt: guest interface {} has no usable host IPv4 address", guest_index);
                    RET_NET_ERRNO(SCE_NET_ERROR_EADDRNOTAVAIL);
                }
            } else {
                RET_NET_ERRNO(SCE_NET_ERROR_EADDRNOTAVAIL);
            }
            result = host_socket->set_guest_multicast_interface(guest_value, host_address);
        } else {
            result = sock->set_socket_options(level, optname, option_value, optlen);
        }
    } else if (sock) {
        result = sock->set_socket_options(level, optname, option_value, optlen);
    }
    LOG_INFO_IF(log_socket_options || result != 0, "sceNetSetsockopt completed sid={} level={} optname={} result={}",
        sid, log_hex(static_cast<int>(level)), log_hex(static_cast<int>(optname)), log_hex(result));
    RET_NET_ERRNO(result);
}

EXPORT(int, sceNetShowIfconfig) {
    TRACY_FUNC(sceNetShowIfconfig);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetShowNetstat) {
    TRACY_FUNC(sceNetShowNetstat);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited) {
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);
    }
    return 0;
}

EXPORT(int, sceNetShowRoute) {
    TRACY_FUNC(sceNetShowRoute);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetShutdown, int sid, int how) {
    TRACY_FUNC(sceNetShutdown, sid, how);
    GET_PROCESS_NET_STATE();
    auto sock = lock_and_find(sid, process_net.socks, emuenv.kernel.mutex);

    RET_NET_ERRNO(sock ? sock->shutdown_socket(how) : SCE_NET_ERROR_EBADF);
}

EXPORT(int, sceNetSocket, Ptr<const char> name, int domain, SceNetSocketType type, SceNetProtocol protocol) {
    TRACY_FUNC(sceNetSocket, name, domain, type, protocol);
    GET_PROCESS_NET_STATE();
    MemState &mem = process_network_context->thread->cpu->mem;
    std::string socket_name;
    if (name && !read_guest_string(mem, name, 256, socket_name))
        RET_NET_ERRNO(SCE_NET_ERROR_EFAULT);
    if (domain != SCE_NET_AF_INET && domain != SCE_NET_AF_ROUTE)
        RET_NET_ERRNO(SCE_NET_ERROR_EPROTONOSUPPORT);
    bool isP2P = (type == SCE_NET_SOCK_DGRAM_P2P || type == SCE_NET_SOCK_STREAM_P2P);

    SocketPtr sock;
    if (domain == SCE_NET_AF_INET && protocol == 0 && name && socket_name == "SceNetDhcp" && is_shell_caller(emuenv, thread_id)) {
        if (type == SCE_NET_SOCK_DGRAM) {
            sock = std::make_shared<DhcpSocket>(
                [ethernet = emuenv.cfg.ethernet_addr, wifi = emuenv.cfg.wifi_addr, pstv = emuenv.cfg.current_config.pstv_mode, dolce = emuenv.cfg.dolce_addr](NetPsInterfaceIndex interface_index) -> std::optional<DhcpHostConfiguration> {
                    auto ethernet_index = ethernet;
                    auto wifi_index = wifi;
                    const auto adapter = net_utils::select_internet_host_address(net_utils::get_all_assigned_addrs(),
                        ethernet_index, wifi_index, interface_index == NETPS_INTERFACE_INDEX_ETHERNET, pstv, dolce);
                    if (!adapter)
                        return std::nullopt;
                    DhcpHostConfiguration config{};
                    if (inet_pton(AF_INET, adapter->addr.c_str(), &config.address) != 1 || inet_pton(AF_INET, adapter->netMask.c_str(), &config.mask) != 1 || inet_pton(AF_INET, adapter->gateway.c_str(), &config.gateway) != 1)
                        return std::nullopt;
                    for (size_t i = 0; i < config.dns.size(); ++i)
                        inet_pton(AF_INET, adapter->dns_servers[i].c_str(), &config.dns[i]);
                    return config;
                });
        } else if (type == SCE_NET_SOCK_ARP) {
            sock = ArpSocket::create_host_backed();
        }
    }
    if (sock) {
        LOG_DEBUG("NetPS DHCP: opened host-backed Shell socket type={}", static_cast<int>(type));
    } else if (domain == SCE_NET_AF_ROUTE) {
        if (type != SCE_NET_SOCK_RAW || protocol != 0)
            RET_NET_ERRNO(SCE_NET_ERROR_EPROTONOSUPPORT);
        sock = std::make_shared<RouteSocket>(process_net);
    } else if (type == SCE_NET_SOCK_ARP) {
        if (protocol != 0)
            RET_NET_ERRNO(SCE_NET_ERROR_EPROTONOSUPPORT);
        const auto adapters = net_utils::get_all_assigned_addrs();
        const auto adapter = net_utils::select_internet_host_address(adapters,
            emuenv.cfg.ethernet_addr, emuenv.cfg.wifi_addr,
            process_net.selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET,
            emuenv.cfg.current_config.pstv_mode, emuenv.cfg.dolce_addr);
        if (!adapter) {
            LOG_WARN("sceNetSocket: no host adapter is available for ARP");
            RET_NET_ERRNO(SCE_NET_ERROR_ENETDOWN);
        }
        int error = 0;
        sock = ArpSocket::create(*adapter, error);
        if (!sock)
            RET_NET_ERRNO(error);
    } else if (domain == SCE_NET_AF_LINK) {
        RET_NET_ERRNO(SCE_NET_ERROR_EAFNOSUPPORT);
    } else {
        std::shared_ptr<PosixSocket> host_socket;
        if (isP2P)
            host_socket = std::make_shared<P2PSocket>(domain, type, protocol);
        else
            host_socket = std::make_shared<PosixSocket>(domain, type, protocol);
        if (host_socket->creation_error) {
            LOG_WARN("sceNetSocket: host socket creation failed domain={} type={} protocol={} error={}",
                domain, static_cast<int>(type), static_cast<int>(protocol), log_hex(host_socket->creation_error));
            RET_NET_ERRNO(host_socket->creation_error);
        }
        sock = std::move(host_socket);
    }

    if (name)
        sock->name = socket_name;
    int id;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (const auto posix_socket = std::dynamic_pointer_cast<PosixSocket>(sock)) {
            const int result = posix_socket->set_stack_tcp_mss_limits(
                process_net.tcp_maxmss_to_advertise, process_net.tcp_maxmss_from_peer);
            if (result != 0) {
                LOG_WARN("sceNetSocket: failed to apply stack TCP MSS limits: {}", log_hex(result));
                RET_NET_ERRNO(result);
            }
        }
        id = ++process_net.next_id;
        process_net.socks.emplace(id, sock);
    }
    LOG_INFO_IF(log_socket_lifecycle, "sceNetSocket name='{}' domain={} type={} protocol={} sid={}",
        name ? socket_name : "<null>", domain, static_cast<int>(type), static_cast<int>(protocol), id);
    return id;
}

EXPORT(int, sceNetSocketAbort, int sid, int flags) {
    TRACY_FUNC(sceNetSocketAbort, sid);
    GET_PROCESS_NET_STATE();
    if ((sid < 0) || (flags < 0) || (flags > (SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION | SCE_NET_SOCKET_ABORT_FLAG_SND_PRESERVATION)))
        RET_NET_ERRNO(SCE_NET_ERROR_EINVAL);

    std::shared_ptr<Socket> sock;
    bool interrupted_icm = false;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto it = process_net.socks.find(sid);
        if (it != process_net.socks.end()) {
            sock = it->second;
            if (sock->sce_icm_waiters && (sock->sce_icm_flags & SCE_NETPS_SOCKET_CONNECTING)) {
                sock->sce_icm_error = -SCE_NET_EINTR;
                sock->sce_icm_flags = (sock->sce_icm_flags & ~SCE_NETPS_SOCKET_CONNECTING) | SCE_NETPS_SOCKET_ERROR_NOTICE;
                sock->sce_icm_driver_index = -1;
                const auto remove_pending = [&sock](NetState &net) {
                    std::erase_if(net.pending_icm_sockets, [&sock](const std::weak_ptr<Socket> &pending) {
                        const auto candidate = pending.lock();
                        return !candidate || candidate == sock;
                    });
                    net.auto_connect_cond_var.notify_all();
                };
                remove_pending(process_net);
                if (&process_net != &emuenv.net)
                    remove_pending(emuenv.net);
                for (const auto &[id, epoll] : process_net.epolls)
                    epoll->wakeup(sock);
                interrupted_icm = true;
            }
        }
    }
    if (interrupted_icm)
        return 0;
    RET_NET_ERRNO(sock ? sock->abort(flags) : SCE_NET_ERROR_EBADF);
}

int close_net_socket(EmuEnvState &emuenv, int thread_id, int sid) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, "close_net_socket");
    if (!process_network_context)
        return process_network_context.error();
    NetState &process_net = *process_network_context->net;
    std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    const auto sock = util::find(sid, process_net.socks);
    if (!sock)
        return SCE_NET_ERROR_EBADF;
    const int result = sock->close();
    if (result >= 0)
        process_net.socks.erase(sid);
    return result;
}

EXPORT(int, sceNetSocketClose, int sid) {
    TRACY_FUNC(sceNetSocketClose, sid);
    GET_PROCESS_NET_STATE();
    int result = 0;
    {
        std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto sock = util::find(sid, process_net.socks);
        if (sock) {
            result = sock->close();
            if (result >= 0)
                process_net.socks.erase(sid);
        } else
            result = SCE_NET_ERROR_EBADF;
    }

    LOG_INFO_IF(log_socket_lifecycle, "sceNetSocketClose sid={} result={}", sid, log_hex(result));
    RET_NET_ERRNO(result);
}

EXPORT(int, sceNetTerm) {
    TRACY_FUNC(sceNetTerm);
    GET_PROCESS_NET_STATE();
    if (!process_net.inited) {
        RET_NET_ERRNO(SCE_NET_ERROR_ENOTINIT);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    process_net.inited = false;
    return 0;
}

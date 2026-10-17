// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/dhcp_socket.h>
#include <util/log.h>

#include <algorithm>
#include <cstring>
#include <span>

namespace {
constexpr uint16_t server_port = 67;
constexpr uint16_t client_port = 68;
constexpr size_t cookie_offset = 236;
constexpr std::array<uint8_t, 4> cookie{ 99, 130, 83, 99 };
constexpr size_t options_offset = cookie_offset + cookie.size();

enum class Option : uint8_t {
    Pad = 0,
    Mask = 1,
    Router = 3,
    Dns = 6,
    RequestedAddress = 50,
    LeaseTime = 51,
    MessageType = 53,
    Server = 54,
    End = 255
};
enum class Message : uint8_t { Discover = 1,
    Offer = 2,
    Request = 3,
    Ack = 5,
    Nak = 6 };

struct Request {
    Message type{};
    uint32_t address = 0;
    uint32_t server = 0;
};

std::optional<Request> parse_request(std::span<const uint8_t> data) {
    if (data.size() <= options_offset || data[0] != 1 || data[1] != 1 || data[2] != 6 || !std::equal(cookie.begin(), cookie.end(), data.begin() + cookie_offset))
        return std::nullopt;

    Request request;
    for (size_t i = options_offset; i < data.size();) {
        const auto option = static_cast<Option>(data[i++]);
        if (option == Option::Pad)
            continue;
        if (option == Option::End) {
            if (request.type == Message::Request && !request.address)
                std::memcpy(&request.address, data.data() + 12, 4);
            return request;
        }
        if (i == data.size() || data[i] > data.size() - i - 1)
            return std::nullopt;
        const size_t size = data[i++];
        if (option == Option::MessageType && size == 1)
            request.type = static_cast<Message>(data[i]);
        if (option == Option::RequestedAddress && size == 4)
            std::memcpy(&request.address, data.data() + i, 4);
        if (option == Option::Server && size == 4)
            std::memcpy(&request.server, data.data() + i, 4);
        i += size;
    }
    return std::nullopt;
}

void write_address(SceNetSockaddr *out, unsigned int *len, uint16_t port, uint32_t address) {
    SceNetSockaddrIn result{};
    result.sin_len = sizeof(result);
    result.sin_family = SCE_NET_AF_INET;
    result.sin_port = htons(port);
    result.sin_addr.s_addr = address;
    std::memcpy(out, &result, std::min<size_t>(*len, sizeof(result)));
    *len = sizeof(result);
}
} // namespace

DhcpSocket::DhcpSocket(NetPsInterfaceIndex interface_index, HostConfiguration host)
    : Socket(SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, 0)
    , interface_index(interface_index)
    , host([host = std::move(host)](NetPsInterfaceIndex) { return host(); }) {}

DhcpSocket::DhcpSocket(InterfaceHostConfiguration host)
    : Socket(SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, 0)
    , interface_index(static_cast<NetPsInterfaceIndex>(0))
    , host(std::move(host)) {}

int DhcpSocket::bind(const SceNetSockaddr *addr, unsigned int addrlen) {
    SceNetSockaddrIn address{};
    if (!addr || addrlen != sizeof(address))
        return SCE_NET_ERROR_EINVAL;
    std::memcpy(&address, addr, sizeof(address));
    if (address.sin_family != SCE_NET_AF_INET || address.sin_port != htons(client_port) || address.sin_addr.s_addr != 0)
        return SCE_NET_ERROR_EADDRNOTAVAIL;
    const std::lock_guard lock(mutex);
    if (closed || bound)
        return closed ? SCE_NET_ERROR_EBADF : SCE_NET_ERROR_EINVAL;
    bound = true;
    return 0;
}

int DhcpSocket::send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) {
    SceNetSockaddrIn dest{};
    if (!msg || !to || tolen != sizeof(dest) || len > 65507 || (flags & ~SCE_NET_MSG_DONTWAIT))
        return SCE_NET_ERROR_EINVAL;
    std::memcpy(&dest, to, sizeof(dest));
    if (dest.sin_family != SCE_NET_AF_INET || dest.sin_port != htons(server_port))
        return SCE_NET_ERROR_EOPNOTSUPP;

    const auto *bytes = static_cast<const uint8_t *>(msg);
    const auto request = parse_request({ bytes, len });
    if (!request)
        return SCE_NET_ERROR_EINVAL;

    const std::lock_guard lock(mutex);
    if (closed)
        return SCE_NET_ERROR_EBADF;
    if (!bound || !(sce_options.load() & SCE_NET_SO_OPTION_8000) || multicast_interface == 0)
        return SCE_NET_ERROR_EINVAL;
    if (dest.sin_addr.s_addr == INADDR_BROADCAST && !broadcast)
        return SCE_NET_ERROR_EACCES;
    if (request->type != Message::Discover && request->type != Message::Request)
        return static_cast<int>(len);

    const auto selected_interface = static_cast<NetPsInterfaceIndex>(ntohl(multicast_interface));
    const auto config = host(selected_interface);
    if (!config || !config->address || !config->mask || !config->gateway || !config->dns[0]) {
        LOG_WARN("NetPS DHCP: selected host adapter has no usable IPv4 configuration (address, mask, gateway, DNS)");
        return SCE_NET_ERROR_ENETDOWN;
    }

    // The local server identifies itself with the projected host address, not the LAN router.
    const uint32_t server = config->address;
    if ((request->server && request->server != server) || (dest.sin_addr.s_addr != INADDR_BROADCAST && dest.sin_addr.s_addr != server))
        return static_cast<int>(len);
    if (replies.size() == 8)
        return SCE_NET_ERROR_ENOBUFS;

    const auto type = request->type == Message::Discover ? Message::Offer : request->address == config->address ? Message::Ack
                                                                                                                : Message::Nak;
    Reply reply{ server, {} };
    auto &data = reply.data;
    std::copy_n(bytes, 44, data.begin());
    data[0] = 2;
    std::fill_n(data.begin() + 12, 16, 0);
    if (type != Message::Nak)
        std::memcpy(data.data() + 16, &config->address, 4);
    std::copy(cookie.begin(), cookie.end(), data.begin() + cookie_offset);
    size_t cursor = options_offset;
    const auto option = [&](Option code, const void *value, uint8_t length) {
        data[cursor++] = static_cast<uint8_t>(code);
        data[cursor++] = length;
        std::memcpy(data.data() + cursor, value, length);
        cursor += length;
    };
    option(Option::MessageType, &type, 1);
    option(Option::Server, &server, 4);
    if (type != Message::Nak) {
        const uint32_t lease_seconds = htonl(600);
        option(Option::LeaseTime, &lease_seconds, 4);
        option(Option::Mask, &config->mask, 4);
        option(Option::Router, &config->gateway, 4);
        option(Option::Dns, config->dns.data(), config->dns[1] ? 8 : 4);
    }
    data[cursor] = static_cast<uint8_t>(Option::End);
    replies.push_back(reply);
    ready.notify_one();
    LOG_DEBUG("NetPS DHCP: local {} queued on guest interface {}",
        type == Message::Offer ? "OFFER" : type == Message::Ack ? "ACK"
                                                                : "NAK",
        static_cast<int>(selected_interface));
    return static_cast<int>(len);
}

int DhcpSocket::recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) {
    if ((len && !buf) || (from && !fromlen) || (flags & ~(SCE_NET_MSG_DONTWAIT | SCE_NET_MSG_PEEK)))
        return SCE_NET_ERROR_EINVAL;
    std::unique_lock lock(mutex);
    if (!(flags & SCE_NET_MSG_DONTWAIT))
        ready.wait(lock, [&] { return closed || interrupted || nonblocking || !replies.empty(); });
    if (closed)
        return SCE_NET_ERROR_EBADF;
    if (interrupted) {
        interrupted = false;
        return SCE_NET_ERROR_EINTR;
    }
    if (replies.empty())
        return SCE_NET_ERROR_EWOULDBLOCK;
    const auto &reply = replies.front();
    const size_t count = std::min<size_t>(len, reply.data.size());
    if (count)
        std::memcpy(buf, reply.data.data(), count);
    if (from)
        write_address(from, fromlen, server_port, reply.server);
    if (!(flags & SCE_NET_MSG_PEEK)) {
        LOG_DEBUG("NetPS DHCP: local reply type {} read by guest interface {}", reply.data[options_offset + 2], ntohl(multicast_interface));
        replies.pop_front();
    }
    return static_cast<int>(count);
}

int DhcpSocket::set_socket_options(int level, int name, const void *value, unsigned int len) {
    const std::lock_guard lock(mutex);
    if (closed)
        return SCE_NET_ERROR_EBADF;
    if (level == SCE_NET_IPPROTO_IP && name == SCE_NET_IP_MULTICAST_TTL && value && len == 1) {
        std::memcpy(&multicast_ttl, value, 1);
        return 0;
    }
    int option = 0;
    if (!value || len != sizeof(option))
        return SCE_NET_ERROR_EINVAL;
    std::memcpy(&option, value, sizeof(option));
    if (level == SCE_NET_IPPROTO_IP && name == SCE_NET_IP_MULTICAST_IF) {
        const uint32_t guest_index = ntohl(static_cast<uint32_t>(option));
        if (guest_index != 0 && (guest_index != NETPS_INTERFACE_INDEX_ETHERNET && guest_index != NETPS_INTERFACE_INDEX_WIFI))
            return SCE_NET_ERROR_EADDRNOTAVAIL;
        if (guest_index != 0 && interface_index != 0 && guest_index != static_cast<uint32_t>(interface_index))
            return SCE_NET_ERROR_EADDRNOTAVAIL;
        if (multicast_interface != static_cast<uint32_t>(option))
            replies.clear();
        multicast_interface = option;
        return 0;
    }
    if (level != SCE_NET_SOL_SOCKET)
        return SCE_NET_ERROR_EOPNOTSUPP;
    switch (name) {
    case SCE_NET_SO_BROADCAST: broadcast = option != 0; break;
    case SCE_NET_SO_REUSEPORT: reuse_port = option; break;
    case SCE_NET_SO_ONESBCAST: sockopt_so_onesbcast = option; break;
    case SCE_NET_SO_TPPOLICY: thread_policy = option; break;
    case SCE_NET_SO_NBIO:
        nonblocking = option != 0;
        ready.notify_all();
        break;
    case SCE_NET_SO_OPTION_8000:
    case SCE_NET_SO_OPTION_10000:
        if (option)
            sce_options.fetch_or(static_cast<uint32_t>(name));
        else {
            sce_options.fetch_and(~static_cast<uint32_t>(name));
            if (name == SCE_NET_SO_OPTION_8000)
                replies.clear();
        }
        break;
    default: return SCE_NET_ERROR_EOPNOTSUPP;
    }
    return 0;
}

std::optional<int> DhcpSocket::get_option(int level, int name) const {
    if (level == SCE_NET_IPPROTO_IP && name == SCE_NET_IP_MULTICAST_IF)
        return static_cast<int>(multicast_interface);
    if (level != SCE_NET_SOL_SOCKET)
        return std::nullopt;
    switch (name) {
    case SCE_NET_SO_BROADCAST: return broadcast;
    case SCE_NET_SO_REUSEPORT: return reuse_port;
    case SCE_NET_SO_ONESBCAST: return sockopt_so_onesbcast;
    case SCE_NET_SO_TPPOLICY: return thread_policy;
    case SCE_NET_SO_NBIO: return nonblocking;
    case SCE_NET_SO_TYPE: return sce_type;
    case SCE_NET_SO_OPTION_8000: return sce_options.load() & SCE_NET_SO_OPTION_8000;
    case SCE_NET_SO_OPTION_10000: return (sce_options.load() & SCE_NET_SO_OPTION_10000) != 0;
    default: return std::nullopt;
    }
}

int DhcpSocket::get_socket_options(int level, int name, void *value, unsigned int *len) {
    const std::lock_guard lock(mutex);
    if (closed)
        return SCE_NET_ERROR_EBADF;
    if (!value || !len)
        return SCE_NET_ERROR_EFAULT;
    if (level == SCE_NET_IPPROTO_IP && name == SCE_NET_IP_MULTICAST_TTL) {
        if (*len < 1)
            return SCE_NET_ERROR_EFAULT;
        std::memcpy(value, &multicast_ttl, 1);
        *len = 1;
        return 0;
    }
    const auto option = get_option(level, name);
    if (!option)
        return SCE_NET_ERROR_EOPNOTSUPP;
    if (*len < sizeof(*option))
        return SCE_NET_ERROR_EFAULT;
    std::memcpy(value, &*option, sizeof(*option));
    *len = sizeof(*option);
    return 0;
}

int DhcpSocket::get_socket_address(SceNetSockaddr *addr, unsigned int *len) {
    if (!addr || !len)
        return SCE_NET_ERROR_EFAULT;
    const std::lock_guard lock(mutex);
    if (closed)
        return SCE_NET_ERROR_EBADF;
    write_address(addr, len, bound ? client_port : 0, 0);
    return 0;
}

int DhcpSocket::abort(int flags) {
    const std::lock_guard lock(mutex);
    interrupted = true;
    if (!(flags & SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION))
        replies.clear();
    ready.notify_all();
    return 0;
}

int DhcpSocket::close() {
    const std::lock_guard lock(mutex);
    closed = true;
    replies.clear();
    ready.notify_all();
    return 0;
}

uint32_t DhcpSocket::poll_virtual_events() {
    const std::lock_guard lock(mutex);
    if (closed)
        return SCE_NET_EPOLLERR;
    return replies.empty() ? 0u : static_cast<uint32_t>(SCE_NET_EPOLLIN);
}

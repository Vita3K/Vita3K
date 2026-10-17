// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/arpsocket.h>
#include <net/packet_capture.h>
#include <util/log.h>
#include <util/net_utils.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

struct ArpSocket::Impl {
    std::mutex mutex;
    std::deque<net_arp::PacketBytes> packets;
    net_arp::EthernetAddress hardware{};
    bool closed = false;
    bool interrupted = false;
    bool nonblocking = false;
    int thread_policy = 0;
    int capture_error = 0;
    std::unique_ptr<PacketCapture> capture;
};

ArpSocket::ArpSocket(std::unique_ptr<Impl> state)
    : Socket(SCE_NET_AF_INET, SCE_NET_SOCK_ARP, 0)
    , impl(std::move(state)) {}

ArpSocket::~ArpSocket() { close(); }

std::shared_ptr<ArpSocket> ArpSocket::create(const net_utils::AssignedAddr &adapter, int &error) {
    auto capture = PacketCapture::open(adapter, "arp or (vlan and arp)", error);
    if (!capture)
        return {};
    auto state = std::make_unique<Impl>();
    state->capture = std::move(capture);
    state->hardware = adapter.hardware_address;
    error = 0;
    LOG_DEBUG("NetPS ARP: capture started on the selected host adapter");
    return std::shared_ptr<ArpSocket>(new ArpSocket(std::move(state)));
}

std::shared_ptr<ArpSocket> ArpSocket::create_host_backed() {
    return std::shared_ptr<ArpSocket>(new ArpSocket(std::make_unique<Impl>()));
}

bool ArpSocket::has_virtual_readiness() const { return true; }

uint32_t ArpSocket::poll_virtual_events() {
    const std::lock_guard lock(impl->mutex);
    if (impl->closed)
        return SCE_NET_EPOLLERR;
    if (impl->capture_error)
        return SCE_NET_EPOLLERR;
    if (!impl->capture)
        return 0;
    for (int i = 0; i < 32 && impl->packets.size() < 512 / sizeof(net_arp::PacketBytes); ++i) {
        std::span<const uint8_t> frame;
        const int result = impl->capture->read(frame);
        if (result == 0)
            break;
        if (result < 0) {
            impl->capture_error = result;
            break;
        }
        const auto packet = net_arp::extract_ethernet_packet(frame);
        if (!packet || std::equal(impl->hardware.begin(), impl->hardware.end(), frame.begin() + 6))
            continue;
        impl->packets.push_back(*packet);
    }
    return (impl->packets.empty() ? 0u : static_cast<uint32_t>(SCE_NET_EPOLLIN)) | (impl->capture_error ? static_cast<uint32_t>(SCE_NET_EPOLLERR) : 0u);
}

int ArpSocket::send_probe(const net_arp::Ipv4Address &sender, const net_arp::Ipv4Address &target) {
    const std::lock_guard lock(impl->mutex);
    if (impl->closed)
        return SCE_NET_ERROR_EBADF;
    if (!impl->capture) {
        // The address is already assigned and managed by the host TCP/IP stack.
        const auto addresses = net_utils::get_all_assigned_addrs();
        const bool assigned = std::any_of(addresses.begin(), addresses.end(), [&](const auto &adapter) {
            net_arp::Ipv4Address ip{};
            return adapter.link_up && inet_pton(AF_INET, adapter.addr.c_str(), ip.data()) == 1 && ip == target;
        });
        LOG_DEBUG("NetPS DHCP: probe target is assigned to an active host adapter: {}", assigned);
        return assigned ? 0 : SCE_NET_ERROR_EADDRNOTAVAIL;
    }
    const auto frame = net_arp::make_ethernet_request(impl->hardware, sender, target);
    return impl->capture->send(frame);
}

int ArpSocket::abort(int flags) {
    if (flags & SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION) {
        const std::lock_guard lock(impl->mutex);
        impl->interrupted = true;
    }
    return 0;
}

int ArpSocket::close() {
    const std::lock_guard lock(impl->mutex);
    if (!impl->closed) {
        impl->closed = true;
        impl->capture.reset();
        impl->packets.clear();
    }
    return 0;
}

int ArpSocket::recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) {
    if ((len && !buf) || (from && !fromlen))
        return SCE_NET_ERROR_EFAULT;
    if (flags & ~(SCE_NET_MSG_PEEK | SCE_NET_MSG_DONTWAIT))
        return SCE_NET_ERROR_EOPNOTSUPP;
    for (;;) {
        poll_virtual_events();
        {
            const std::lock_guard lock(impl->mutex);
            if (impl->interrupted) {
                impl->interrupted = false;
                return SCE_NET_ERROR_EINTR;
            }
            if (impl->closed)
                return SCE_NET_ERROR_EBADF;
            if (!impl->packets.empty()) {
                const auto count = std::min<size_t>(len, impl->packets.front().size());
                if (count)
                    std::memcpy(buf, impl->packets.front().data(), count);
                if (from) {
                    SceNetSockaddrIn address{};
                    address.sin_len = sizeof(address);
                    address.sin_family = SCE_NET_AF_INET;
                    std::memcpy(from, &address, std::min<size_t>(*fromlen, sizeof(address)));
                    *fromlen = sizeof(address);
                }
                if (!(flags & SCE_NET_MSG_PEEK))
                    impl->packets.pop_front();
                return static_cast<int>(count);
            }
            if (impl->capture_error)
                return impl->capture_error;
            if (impl->nonblocking || (flags & SCE_NET_MSG_DONTWAIT))
                return SCE_NET_ERROR_EWOULDBLOCK;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

int ArpSocket::set_socket_options(int level, int optname, const void *value, unsigned int length) {
    if (level != SCE_NET_SOL_SOCKET || !value || length < sizeof(int))
        return SCE_NET_ERROR_EINVAL;
    int option = 0;
    std::memcpy(&option, value, sizeof(option));
    const std::lock_guard lock(impl->mutex);
    if (impl->closed)
        return SCE_NET_ERROR_EBADF;
    if (optname == SCE_NET_SO_NBIO)
        impl->nonblocking = option != 0;
    else if (optname == SCE_NET_SO_TPPOLICY)
        impl->thread_policy = option;
    else if (optname == SCE_NET_SO_OPTION_8000 || optname == SCE_NET_SO_OPTION_10000) {
        if (option)
            sce_options.fetch_or(static_cast<uint32_t>(optname));
        else
            sce_options.fetch_and(~static_cast<uint32_t>(optname));
    } else
        return SCE_NET_ERROR_EOPNOTSUPP;
    return 0;
}

int ArpSocket::get_socket_options(int level, int optname, void *value, unsigned int *length) {
    if (level != SCE_NET_SOL_SOCKET || !value || !length || *length < sizeof(int))
        return SCE_NET_ERROR_EINVAL;
    const std::lock_guard lock(impl->mutex);
    if (impl->closed)
        return SCE_NET_ERROR_EBADF;
    int option = 0;
    if (optname == SCE_NET_SO_NBIO)
        option = impl->nonblocking;
    else if (optname == SCE_NET_SO_TPPOLICY)
        option = impl->thread_policy;
    else if (optname == SCE_NET_SO_OPTION_8000)
        option = sce_options.load() & SCE_NET_SO_OPTION_8000;
    else if (optname == SCE_NET_SO_OPTION_10000)
        option = (sce_options.load() & SCE_NET_SO_OPTION_10000) != 0;
    else if (optname == SCE_NET_SO_TYPE)
        option = SCE_NET_SOCK_ARP;
    else
        return SCE_NET_ERROR_EOPNOTSUPP;
    std::memcpy(value, &option, sizeof(option));
    *length = sizeof(option);
    return 0;
}

int ArpSocket::shutdown_socket(int) { return SCE_NET_ERROR_EOPNOTSUPP; }
int ArpSocket::bind(const SceNetSockaddr *, unsigned int) { return SCE_NET_ERROR_EOPNOTSUPP; }
int ArpSocket::send_packet(const void *, unsigned int, int, const SceNetSockaddr *, unsigned int) { return SCE_NET_ERROR_EOPNOTSUPP; }
int ArpSocket::connect(const SceNetSockaddr *, unsigned int) { return SCE_NET_ERROR_EOPNOTSUPP; }
SocketPtr ArpSocket::accept(SceNetSockaddr *, unsigned int *, int &err) {
    err = SCE_NET_ERROR_EOPNOTSUPP;
    return {};
}
int ArpSocket::listen(int) { return SCE_NET_ERROR_EOPNOTSUPP; }
int ArpSocket::get_peer_address(SceNetSockaddr *, unsigned int *) { return SCE_NET_ERROR_EOPNOTSUPP; }
int ArpSocket::get_socket_address(SceNetSockaddr *, unsigned int *) { return SCE_NET_ERROR_EOPNOTSUPP; }

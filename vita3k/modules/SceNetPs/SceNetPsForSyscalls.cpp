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

#include <module/module.h>

#include "../SceAppMgr/SceAppMgr.h"
#include "../SceLibKernel/SceLibKernel.h"
#include "../SceNet/SceNet.h"
#include "../SceSblACMgr/SceSblACMgrForDriver.h"
#include "SceNetPsForSyscalls.h"
#include <appmgr/functions.h>

#include <cpu/state.h>
#include <kernel/callback.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <net/arpsocket.h>
#include <net/netdrv.h>
#include <net/socket.h>
#include <net/state.h>
#include <net/virtual_wifi.h>
#include <util/lock_and_find.h>
#include <util/net_utils.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

TRACY_MODULE_NAME(SceNetSyscall);

static const bool log_enabled = false;

enum : uint32_t {
    NETPS_DRIVER_EVENT_LINK_UP = 4,
    NETPS_DRIVER_EVENT_LINK_DOWN = 8,
};

template <typename T>
static bool read_guest_value(MemState &mem, Ptr<T> source, std::remove_const_t<T> &value) {
    return static_cast<bool>(source) && read_guest_memory(mem, source.address(), &value, sizeof(value));
}

static int net_syscall_result(int result) {
    const auto error_code = static_cast<uint32_t>(result);
    if ((error_code & 0xffff0000u) != 0x80410000u)
        return result;

    return -static_cast<int>(static_cast<SceNetKernelErrorCode>(error_code & 0xffu));
}

#define NET_SYSCALL_RESULT(result)                                                       \
    ([&]() {                                                                             \
        const int _result = net_syscall_result(result);                                  \
        if (_result < 0) {                                                               \
            LOG_ERROR("{} returned syscall errno {}", export_name, log_hex(_result));    \
            return RET_ERROR(_result);                                                   \
        }                                                                                \
        LOG_INFO_IF(log_enabled, "{} returned syscall result {}", export_name, _result); \
        return _result;                                                                  \
    }())

enum SceNetPsControlCommand : int32_t {
    SCE_NETPS_CONTROL_GET_STATISTICS = 0x00000001,
    SCE_NETPS_CONTROL_GET_DNS_CONFIG = 0x00000002,
    SCE_NETPS_CONTROL_GET_CONNECTION_PARAM = 0x00000004,
    SCE_NETPS_CONTROL_GET_PROMISCUOUS = 0x00000013,
    SCE_NETPS_CONTROL_GET_RANDOM = 0x00000014,
    SCE_NETPS_CONTROL_GET_SLEEP_COUNTS = 0x00000016,
    SCE_NETPS_CONTROL_GET_THREAD_LIST = 0x00000021,
    SCE_NETPS_CONTROL_TAKE_SENDERS = 0x00000022,
    SCE_NETPS_CONTROL_TAKE_DRIVER_EVENTS = 0x10000002,
    SCE_NETPS_CONTROL_GET_EMULATION = 0x10000012,
    SCE_NETPS_CONTROL_GET_PROCESS_POLICY = 0x10000017,
    SCE_NETPS_CONTROL_GET_ERROR = 0x10000018,
    SCE_NETPS_CONTROL_GET_THREAD_MODE = 0x10000019,
    SCE_NETPS_CONTROL_SET_DNS_CONFIG = 0x20000002,
    SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK = 0x20000003,
    SCE_NETPS_CONTROL_SET_CONNECTION_PARAM = 0x20000004,
    SCE_NETPS_CONTROL_POST_EVENTS = 0x20000005,
    SCE_NETPS_CONTROL_UPDATE_CONNECTIONS = 0x20000006,
    SCE_NETPS_CONTROL_UNREGISTER_DRIVER_CALLBACK = 0x20000007,
    SCE_NETPS_CONTROL_RESET_IDLE_TIME = 0x20000011,
    SCE_NETPS_CONTROL_SET_EMULATION = 0x20000012,
    SCE_NETPS_CONTROL_SET_PROMISCUOUS = 0x20000013,
    SCE_NETPS_CONTROL_SET_PROCESS_POLICY = 0x20000017,
    SCE_NETPS_CONTROL_SET_ERROR = 0x20000018,
    SCE_NETPS_CONTROL_SET_THREAD_MODE = 0x20000019,
    SCE_NETPS_CONTROL_SOCKET_SUSPEND_POLICY = 0x20000020,
    SCE_NETPS_CONTROL_SET_TCP_MSS = 0x20000023,
    SCE_NETPS_CONTROL_WLAN_SCAN = 0x50100001,
    SCE_NETPS_CONTROL_WLAN_CONNECT = 0x50110001,
    SCE_NETPS_CONTROL_WLAN_DISCONNECT = 0x50110002,
    SCE_NETPS_CONTROL_WLAN_SIGNAL = 0x40110001,
};

static constexpr int SCE_NETPS_DESCRIPTOR_CTL_WATCH = 11;

enum SceNetPsIoctlCommand : uint32_t {
    SCE_NETPS_IOCTL_GET_IF_FLAGS = 0xC0206911,
    SCE_NETPS_IOCTL_SET_IF_FLAGS = 0x80206910,
    SCE_NETPS_IOCTL_SET_IF_ADDRESS = 0x80206919,
    SCE_NETPS_IOCTL_ADD_IF_ALIAS = 0x8040691A,
    SCE_NETPS_IOCTL_SET_IF_MTU = 0x8020697F,
    SCE_NETPS_IOCTL_SET_P2P_KEY = 0x802450C9,
};

template <>
std::string to_debug_str<SceNetPsControlCommand>(const MemState &, SceNetPsControlCommand command) {
    switch (command) {
    case SCE_NETPS_CONTROL_GET_STATISTICS: return "SCE_NETPS_CONTROL_GET_STATISTICS";
    case SCE_NETPS_CONTROL_GET_DNS_CONFIG: return "SCE_NETPS_CONTROL_GET_DNS_CONFIG";
    case SCE_NETPS_CONTROL_GET_CONNECTION_PARAM: return "SCE_NETPS_CONTROL_GET_CONNECTION_PARAM";
    case SCE_NETPS_CONTROL_GET_PROMISCUOUS: return "SCE_NETPS_CONTROL_GET_PROMISCUOUS";
    case SCE_NETPS_CONTROL_GET_RANDOM: return "SCE_NETPS_CONTROL_GET_RANDOM";
    case SCE_NETPS_CONTROL_GET_SLEEP_COUNTS: return "SCE_NETPS_CONTROL_GET_SLEEP_COUNTS";
    case SCE_NETPS_CONTROL_GET_THREAD_LIST: return "SCE_NETPS_CONTROL_GET_THREAD_LIST";
    case SCE_NETPS_CONTROL_TAKE_SENDERS: return "SCE_NETPS_CONTROL_TAKE_SENDERS";
    case SCE_NETPS_CONTROL_TAKE_DRIVER_EVENTS: return "SCE_NETPS_CONTROL_TAKE_DRIVER_EVENTS";
    case SCE_NETPS_CONTROL_GET_EMULATION: return "SCE_NETPS_CONTROL_GET_EMULATION";
    case SCE_NETPS_CONTROL_GET_PROCESS_POLICY: return "SCE_NETPS_CONTROL_GET_PROCESS_POLICY";
    case SCE_NETPS_CONTROL_GET_ERROR: return "SCE_NETPS_CONTROL_GET_ERROR";
    case SCE_NETPS_CONTROL_GET_THREAD_MODE: return "SCE_NETPS_CONTROL_GET_THREAD_MODE";
    case SCE_NETPS_CONTROL_SET_DNS_CONFIG: return "SCE_NETPS_CONTROL_SET_DNS_CONFIG";
    case SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK: return "SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK";
    case SCE_NETPS_CONTROL_SET_CONNECTION_PARAM: return "SCE_NETPS_CONTROL_SET_CONNECTION_PARAM";
    case SCE_NETPS_CONTROL_POST_EVENTS: return "SCE_NETPS_CONTROL_POST_EVENTS";
    case SCE_NETPS_CONTROL_UPDATE_CONNECTIONS: return "SCE_NETPS_CONTROL_UPDATE_CONNECTIONS";
    case SCE_NETPS_CONTROL_UNREGISTER_DRIVER_CALLBACK: return "SCE_NETPS_CONTROL_UNREGISTER_DRIVER_CALLBACK";
    case SCE_NETPS_CONTROL_RESET_IDLE_TIME: return "SCE_NETPS_CONTROL_RESET_IDLE_TIME";
    case SCE_NETPS_CONTROL_SET_EMULATION: return "SCE_NETPS_CONTROL_SET_EMULATION";
    case SCE_NETPS_CONTROL_SET_PROMISCUOUS: return "SCE_NETPS_CONTROL_SET_PROMISCUOUS";
    case SCE_NETPS_CONTROL_SET_PROCESS_POLICY: return "SCE_NETPS_CONTROL_SET_PROCESS_POLICY";
    case SCE_NETPS_CONTROL_SET_ERROR: return "SCE_NETPS_CONTROL_SET_ERROR";
    case SCE_NETPS_CONTROL_SET_THREAD_MODE: return "SCE_NETPS_CONTROL_SET_THREAD_MODE";
    case SCE_NETPS_CONTROL_SOCKET_SUSPEND_POLICY: return "SCE_NETPS_CONTROL_SOCKET_SUSPEND_POLICY";
    case SCE_NETPS_CONTROL_SET_TCP_MSS: return "SCE_NETPS_CONTROL_SET_TCP_MSS";
    }
    return fmt::format("UNKNOWN({})", log_hex(static_cast<int32_t>(command)));
}

template <>
std::string to_debug_str<SceNetPsIoctlCommand>(const MemState &, SceNetPsIoctlCommand command) {
    switch (command) {
    case SCE_NETPS_IOCTL_GET_IF_FLAGS: return "SCE_NETPS_IOCTL_GET_IF_FLAGS";
    case SCE_NETPS_IOCTL_SET_IF_FLAGS: return "SCE_NETPS_IOCTL_SET_IF_FLAGS";
    case SCE_NETPS_IOCTL_SET_IF_ADDRESS: return "SCE_NETPS_IOCTL_SET_IF_ADDRESS";
    case SCE_NETPS_IOCTL_ADD_IF_ALIAS: return "SCE_NETPS_IOCTL_ADD_IF_ALIAS";
    case SCE_NETPS_IOCTL_SET_IF_MTU: return "SCE_NETPS_IOCTL_SET_IF_MTU";
    case SCE_NETPS_IOCTL_SET_P2P_KEY: return "SCE_NETPS_IOCTL_SET_P2P_KEY";
    }
    return fmt::format("UNKNOWN({})", log_hex(static_cast<uint32_t>(command)));
}

struct SceNetSyscallEpollWaitParameter {
    int eid;
    Ptr<SceNetEpollEvent> events;
    int maxevents;
    Ptr<int> timeout;
    int do_callbacks;
    int reserved;
};

struct SceNetPsIfreq {
    char name[16];
    union {
        uint32_t flags;
        SceNetSockaddrIn address;
        uint32_t mtu;
        uint32_t reserved[4];
    } value;
};

struct SceNetPsIfAliasReq {
    char name[16];
    SceNetSockaddrIn address;
    SceNetSockaddrIn broadcast_address;
    SceNetSockaddrIn netmask;
};

struct SceNetSyscallP2pKeyRequest {
    SceNetSockaddrIn address;
    uint8_t key[16];
    uint16_t port;
    uint8_t flags;
    uint8_t group;
};

struct SceNetPsInterfaceAddress {
    uint32_t address;
    uint32_t broadcast_address;
    uint32_t broadcast_address_copy;
    uint32_t subnet_mask;
};

struct SceNetPsInterfaceInfo {
    char name[16];
    char parent_name[16];
    uint32_t interface_index;
    uint32_t parent_interface_index;
    SceNetPsInterfaceAddress addresses[2];
    uint32_t flags;
    uint32_t driver_type;
    SceNetEtherAddr hardware_address;
    uint32_t mtu;
    uint32_t driver_mtu;
    uint32_t tx_counters[8];
    uint32_t rx_counters[8];
    uint32_t software_tx_counters[8];
    uint32_t software_rx_counters[8];
    int32_t connection_state;
    int32_t idle_seconds;
    uint32_t private_controls[5];
    int32_t link_status;
    int32_t emulation_seed_present;
    int32_t promiscuous_controls[2];
    int32_t uptime_seconds;
    uint32_t generation;
    uint32_t reserved_tail[11];
};

struct SceNetPsDnsConfig {
    uint32_t dns_addresses[2];
    uint32_t flags;
    uint32_t reserved[7];
};

struct SceNetPsConnectionParam {
    int32_t connect_timeout_seconds;
    int32_t auto_connect_enabled;
    int32_t idle_timeout_seconds;
    int32_t auto_connect_policy;
    int32_t loopback_requested;
};

struct SceNetPsDriverEventControl {
    int32_t callback_id;
    int32_t clear_pending;
    uint32_t reserved[2];
    uint64_t events;
    int32_t error;
    uint32_t reserved2;
};

struct SceNetPsEmulationParam {
    uint16_t version;
    uint16_t option_number;
    uint16_t current_version;
    uint16_t result;
    uint32_t flags;
    uint32_t reserved1;
    uint8_t send[224];
    uint8_t receive[224];
    uint32_t seed;
    uint8_t reserved[44];
};

struct SceNetPsPromiscuousParam {
    int32_t enabled;
    int32_t references;
};

struct SceNetSyscallGetsockoptParam {
    int sid;
    SceNetProtocol level;
    SceNetSocketOption optname;
    Ptr<void> optval;
    Ptr<unsigned int> optlen;
    int reserved;
};

struct SceNetSyscallRecvfromParam {
    int sid;
    Ptr<void> buf;
    unsigned int len;
    int flags;
    Ptr<SceNetSockaddr> from;
    Ptr<unsigned int> fromlen;
};

struct SceNetSyscallSendtoParam {
    int sid;
    Ptr<const void> msg;
    unsigned int len;
    int flags;
    Ptr<const SceNetSockaddr> to;
    unsigned int tolen;
};

struct SceNetSyscallSetsockoptParam {
    int sid;
    SceNetProtocol level;
    SceNetSocketOption optname;
    Ptr<const void> optval;
    unsigned int optlen;
    int reserved;
};

struct SceNetSyscallSysctlParam {
    Ptr<const int> name;
    unsigned int name_length;
    Ptr<void> old_data;
    Ptr<unsigned int> old_length;
    Ptr<const void> new_data;
    unsigned int new_length;
};

static_assert(sizeof(SceNetSyscallEpollWaitParameter) == 24);
static_assert(sizeof(SceNetSyscallGetsockoptParam) == 24);
static_assert(sizeof(SceNetSyscallRecvfromParam) == 24);
static_assert(sizeof(SceNetSyscallSendtoParam) == 24);
static_assert(sizeof(SceNetSyscallSetsockoptParam) == 24);
static_assert(sizeof(SceNetSyscallSysctlParam) == 24);
static_assert(sizeof(SceNetSyscallP2pKeyRequest) == 36);
static_assert(sizeof(SceNetPsInterfaceAddress) == 16);
static_assert(sizeof(SceNetPsIfreq) == 32);
static_assert(offsetof(SceNetPsIfreq, value) == 16);
static_assert(sizeof(SceNetPsIfAliasReq) == 64);
static_assert(sizeof(SceNetPsInterfaceInfo) == 320);
static_assert(offsetof(SceNetPsInterfaceInfo, connection_state) == 224);
static_assert(sizeof(SceNetPsDnsConfig) == 40);
static_assert(offsetof(SceNetPsDnsConfig, flags) == 8);
static_assert(sizeof(SceNetPsConnectionParam) == 20);
static_assert(sizeof(SceNetPsDriverEventControl) == 32);
static_assert(sizeof(SceNetPsEmulationParam) == 512);
static_assert(sizeof(SceNetPsPromiscuousParam) == 8);

static void trace_secondary_dns(EmuEnvState &emuenv, const ThreadStateRef &thread, int sid,
    Address buffer, unsigned int capacity, int result, bool receiving, const char *export_name) {
    if (emuenv.kernel.is_primary_address_space(thread->cpu->mem))
        return;
    const auto context = get_process_network_context(emuenv, thread->id, export_name);
    if (!context)
        return;
    const auto socket = lock_and_find(sid, context->net->socks, emuenv.kernel.mutex);
    if (!socket || socket->sce_type != SCE_NET_SOCK_DGRAM)
        return;
    SceNetSockaddrIn peer{};
    unsigned int peer_length = sizeof(peer);
    if (socket->get_peer_address(reinterpret_cast<SceNetSockaddr *>(&peer), &peer_length) != 0 || ntohs(peer.sin_port) != 53)
        return;

    if (receiving && result >= 12 && capacity >= 12) {
        std::array<uint8_t, 12> header{};
        if (read_guest_memory(thread->cpu->mem, buffer, header.data(), header.size())) {
            LOG_DEBUG_IF(log_enabled, "NetPS DNS: thread={} socket={} received={} response={} rcode={} answers={} truncated={}",
                thread->id, sid, result, (header[2] & 0x80) != 0, header[3] & 0x0f,
                (static_cast<unsigned int>(header[6]) << 8) | header[7], (header[2] & 0x02) != 0);
            return;
        }
    }
    LOG_DEBUG_IF(log_enabled, "NetPS DNS: thread={} socket={} {} result={}", thread->id, sid,
        receiving ? "receive" : "send", log_hex(net_syscall_result(result)));
}

static void wakeup_epolls(NetState &net, const std::shared_ptr<Socket> &sock) {
    for (const auto &[id, epoll] : net.epolls)
        epoll->wakeup(sock);
}

static void notify_net_driver_callbacks(EmuEnvState &emuenv, const std::array<int32_t, 3> &callbacks, uint32_t events) {
    for (const auto id : callbacks) {
        if (id == 0)
            continue;
        const CallbackRef callback = emuenv.kernel.objects.find<Callback>(id);
        const ThreadStatePtr owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
        if (!owner) {
            LOG_WARN("NetPS: driver callback {} or its owner no longer exists", id);
            continue;
        }
        owner->notify_callback(*callback, static_cast<SceInt32>(events), SCE_UID_INVALID_UID);
    }
}

static uint32_t update_net_driver_link_state(NetState &net, int32_t interface_index, bool link_up,
    std::array<int32_t, 3> &callbacks) {
    const auto driver = net.driver_contexts.find(interface_index);
    if (driver == net.driver_contexts.end() || driver->second.host_link_up == link_up)
        return 0;

    driver->second.host_link_up = link_up;
    const uint32_t event = link_up ? NETPS_DRIVER_EVENT_LINK_UP : NETPS_DRIVER_EVENT_LINK_DOWN;
    callbacks = queue_net_driver_events(driver->second.callbacks, event);
    return event;
}

static void update_pending_icm_connects(NetState &net) {
    net.update_pending_icm_connects();
}

static bool parse_ipv4_address(const std::string &address, uint32_t &value) {
#ifdef _WIN32
    return InetPton(AF_INET, address.c_str(), &value) == 1;
#else
    return inet_pton(AF_INET, address.c_str(), &value) == 1;
#endif
}

static std::array<uint32_t, 2> get_host_dns_addresses(const net_utils::AssignedAddr &address) {
    std::array<uint32_t, 2> dns_addresses{};
    for (size_t index = 0; index < address.dns_servers.size(); ++index) {
        if (!address.dns_servers[index].empty())
            parse_ipv4_address(address.dns_servers[index], dns_addresses[index]);
    }
    return dns_addresses;
}

static bool is_usable_host_address(const net_utils::AssignedAddr &address) {
    return address.name != "localhost" && address.addr != "0.0.0.0" && address.addr.rfind("127.", 0) != 0 && address.addr.rfind("169.254.", 0) != 0;
}

static std::array<uint8_t, 6> make_guest_hardware_address(const net_utils::AssignedAddr &host_address, std::string_view interface_name) {
    uint64_t hash = 14695981039346656037ull;
    const auto hash_string = [&hash](std::string_view value) {
        for (const unsigned char character : value) {
            hash ^= character;
            hash *= 1099511628211ull;
        }
        hash ^= 0xFF;
        hash *= 1099511628211ull;
    };
    hash_string(host_address.adapter_id);
    hash_string(host_address.name);
    hash_string(host_address.addr);
    hash_string(interface_name);

    std::array<uint8_t, 6> address{};
    for (auto &byte : address) {
        byte = static_cast<uint8_t>(hash);
        hash >>= 8;
    }
    address[0] = static_cast<uint8_t>((address[0] & 0xFC) | 0x02);
    return address;
}

static bool is_host_interface_index(int32_t interface_index) {
    return interface_index == NETPS_INTERFACE_INDEX_ETHERNET || interface_index == NETPS_INTERFACE_INDEX_WIFI;
}

static std::optional<net_utils::AssignedAddr> get_selected_host_address(EmuEnvState &emuenv, bool ethernet_mode) {
    const auto address = net_utils::select_internet_host_address(
        net_utils::get_all_assigned_addrs(), emuenv.cfg.ethernet_addr, emuenv.cfg.wifi_addr, ethernet_mode,
        emuenv.cfg.current_config.pstv_mode, emuenv.cfg.dolce_addr);
    if (address && address->type != (ethernet_mode ? net_utils::InterfaceType::Ethernet : net_utils::InterfaceType::Wifi))
        LOG_WARN_ONCE("NetPS: using host interface '{}' for virtual {}", address->name, ethernet_mode ? "eth0" : "wlan0");
    if (!address)
        LOG_WARN_ONCE("NetPS: no connected host Ethernet or Wi-Fi interface with a usable IPv4 address");
    return address;
}

static bool add_host_default_route(NetState &net, uint32_t gateway, uint16_t interface_index, const char *interface_name) {
    if (!gateway)
        return false;

    const std::lock_guard<std::mutex> lock(net.route_mutex);
    const auto existing_default_route = std::find_if(net.routes.begin(), net.routes.end(), [](const NetRoute &route) {
        return route.destination == 0 && route.netmask == 0;
    });
    if (existing_default_route != net.routes.end()) {
        if (existing_default_route->gateway == gateway && existing_default_route->interface_index == interface_index)
            return false;
        existing_default_route->gateway = gateway;
        existing_default_route->flags = 0x3;
        existing_default_route->mtu = 1500;
        existing_default_route->interface_index = interface_index;
        existing_default_route->gateway_present = true;
        existing_default_route->interface_name = interface_name;
        return true;
    }

    NetRoute default_route{};
    default_route.gateway = gateway;
    default_route.flags = 0x3;
    default_route.mtu = 1500;
    default_route.interface_index = interface_index;
    default_route.gateway_present = true;
    default_route.interface_name = interface_name;
    net.routes.push_back(default_route);
    return true;
}

static bool initialize_host_network_context(EmuEnvState &emuenv, NetState &net, std::mutex &kernel_mutex,
    const std::optional<net_utils::AssignedAddr> &host_address, const char *interface_name) {
    const size_t interface_flags_index = std::strcmp(interface_name, "eth0") == 0 ? 0 : 1;
    const auto interface_index = interface_flags_index == 0 ? NETPS_INTERFACE_INDEX_ETHERNET : NETPS_INTERFACE_INDEX_WIFI;
    if (!host_address || !is_usable_host_address(*host_address)) {
        std::array<int32_t, 3> callbacks{};
        uint32_t link_event = 0;
        {
            const std::lock_guard<std::mutex> lock(kernel_mutex);
            net.switch_network_context(interface_index);
            net.interface_flags = net.host_interface_flags[interface_flags_index];
            net.host_link_up = host_address && host_address->link_up;
            if (interface_index == NETPS_INTERFACE_INDEX_WIFI && !net.host_link_up)
                net.virtual_wifi_connected = false;
            link_event = update_net_driver_link_state(net, interface_index, net.host_link_up, callbacks);
            net.refresh_connection_state();
            net.set_interface_active(net.host_link_up && (net.interface_flags & 0x41) == 0x41);
            update_pending_icm_connects(net);
        }
        if (link_event != 0)
            notify_net_driver_callbacks(emuenv, callbacks, link_event);
        return false;
    }

    const auto &selected_address = *host_address;
    uint32_t address = 0;
    uint32_t netmask = 0;
    if (!parse_ipv4_address(selected_address.addr, address) || !parse_ipv4_address(selected_address.netMask, netmask)) {
        LOG_WARN("NetPS: invalid host IPv4 address or netmask {}/{}", selected_address.addr, selected_address.netMask);
        return false;
    }

    const uint32_t broadcast = htonl(ntohl(address) | ~ntohl(netmask));
    std::array<int32_t, 3> callbacks{};
    uint32_t link_event = 0;
    {
        const std::lock_guard<std::mutex> lock(kernel_mutex);
        net.switch_network_context(interface_index);
        const int previous_connection_state = net.connection_state;
        net.interface_flags = net.host_interface_flags[interface_flags_index];
        if (!net.interface_address_configured) {
            net.netAddr = address;
            net.netMask = netmask;
            net.broadcastAddr = broadcast;
            net.interface_address_configured = true;
        }
        if (!net.dns_config_initialized) {
            net.dns_addresses = get_host_dns_addresses(selected_address);
            net.dns_config_initialized = true;
        }
        net.host_link_up = selected_address.link_up;
        link_event = update_net_driver_link_state(net, interface_index, net.host_link_up, callbacks);
        net.refresh_connection_state();
        if (previous_connection_state != net.connection_state)
            LOG_DEBUG("NetPS: host initialization for {} changed connection state {} -> {} (address_configured={}, link_up={})",
                interface_name, previous_connection_state, net.connection_state, net.interface_address_configured, net.host_link_up);
        net.set_interface_active(net.host_link_up && (net.interface_flags & 0x41) == 0x41);
        update_pending_icm_connects(net);
    }
    if (link_event != 0)
        notify_net_driver_callbacks(emuenv, callbacks, link_event);

    uint32_t gateway = 0;
    if (parse_ipv4_address(selected_address.gateway, gateway) && add_host_default_route(net, gateway, interface_index, interface_name))
        LOG_INFO_IF(log_enabled, "NetPS: added host default route gateway={} interface={}", selected_address.gateway, interface_name);
    return true;
}

static void start_host_link_monitor(EmuEnvState &emuenv, NetState &net) {
    const std::lock_guard<std::mutex> lock(net.host_link_monitor_mutex);
    if (net.host_link_monitor_running || net.host_link_monitor_thread.joinable())
        return;

    net.host_link_monitor_running = true;
    try {
        net.host_link_monitor_thread = std::thread([&emuenv, &net] {
            std::unique_lock<std::mutex> monitor_lock(net.host_link_monitor_mutex);
            while (!net.host_link_monitor_cond.wait_for(monitor_lock, std::chrono::milliseconds(500), [&net] {
                return !net.host_link_monitor_running;
            })) {
                monitor_lock.unlock();

                const auto active_interface = net.selected_guest_interface(
                    emuenv.cfg.current_config.pstv_mode,
                    emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE);
                const bool ethernet_mode = active_interface == NETPS_INTERFACE_INDEX_ETHERNET;
                bool has_callback = false;
                {
                    const std::lock_guard<std::mutex> kernel_lock(emuenv.kernel.mutex);
                    const auto driver = net.driver_contexts.find(active_interface);
                    has_callback = driver != net.driver_contexts.end()
                        && std::any_of(driver->second.callbacks.begin(), driver->second.callbacks.end(), [](const NetDriverCallback &callback) {
                               return callback.callback_id != 0;
                           });
                }
                if (has_callback) {
                    const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
                    initialize_host_network_context(emuenv, net, emuenv.kernel.mutex, host_address,
                        ethernet_mode ? "eth0" : "wlan0");
                }

                monitor_lock.lock();
            }
        });
    } catch (const std::system_error &error) {
        net.host_link_monitor_running = false;
        LOG_ERROR("NetPS: failed to start host link monitor: {}", error.what());
    }
}

EXPORT(int, sceNetSyscallAccept, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    const MemState &mem = process_network_context->thread->cpu->mem;
    if (addrlen && !is_valid_addr_len(mem, addrlen.address(), sizeof(unsigned int)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (addr && !is_valid_addr_len(mem, addr.address(), sizeof(SceNetSockaddr)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetAccept, sid, addr, addrlen));
}

EXPORT(int, sceNetSyscallBind, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    const MemState &mem = process_network_context->thread->cpu->mem;
    if (addr && !is_valid_addr_len(mem, addr.address(), addrlen))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetBind, sid, addr, addrlen));
}

EXPORT(int, sceNetSyscallClose, int sid) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetSocketClose, sid));
}

EXPORT(int, sceNetSyscallConnect, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    const MemState &mem = process_network_context->thread->cpu->mem;
    if (addr && addrlen < sizeof(SceNetSockaddrIn))
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    if (addr && !is_valid_addr_len(mem, addr.address(), addrlen))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetConnect, sid, addr, addrlen));
}

EXPORT(int, sceNetSyscallControl, int interface_index, int command, Ptr<void> data, int length) {
    TRACY_FUNC(sceNetSyscallControl, interface_index, command, data, length);
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    MemState &mem = process_network_context->thread->cpu->mem;
    if (length < 0)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    if (data && length > 0 && !is_valid_addr_len(mem, data.address(), static_cast<size_t>(length)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    std::vector<uint8_t> control_buffer(static_cast<size_t>(length));
    if (data && length > 0 && !read_guest_memory(mem, data.address(), control_buffer.data(), control_buffer.size()))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    void *control_data = data ? control_buffer.data() : nullptr;
    size_t control_output_offset = 0;
    size_t control_output_size = 0;
    const auto mark_control_output = [&](size_t offset, size_t size) {
        control_output_offset = offset;
        control_output_size = size;
    };
    const auto commit_control_output = [&] {
        return control_output_size == 0
            || write_guest_memory(mem, data.address() + static_cast<Address>(control_output_offset),
                control_buffer.data() + control_output_offset, control_output_size);
    };

    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_process_id)
        return NET_SYSCALL_RESULT(SCE_KERNEL_ERROR_ERROR);
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        emuenv.net.driver_activity.register_process(*caller_process_id, process_network_context->net->process_policy);
    }
    LOG_DEBUG_IF(log_enabled, "sceNetSyscallControl pid={} interface={} command={} ({}) length={}",
        *caller_process_id, interface_index,
        to_debug_str(emuenv.mem, static_cast<SceNetPsControlCommand>(command)), log_hex(command), length);
    switch (command) {
    case SCE_NETPS_CONTROL_WLAN_SCAN:
    case SCE_NETPS_CONTROL_WLAN_CONNECT: {
        if (interface_index != NETPS_INTERFACE_INDEX_WIFI)
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        if (!data || length <= 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const auto address = get_selected_host_address(emuenv, false);
        if (!address && process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_WIFI) {
            initialize_host_network_context(emuenv, *process_network_context->net, emuenv.kernel.mutex, address, "wlan0");
        }
        const auto ssid = address ? net_utils::get_virtual_wifi_ssid(*address) : std::nullopt;
        auto buffer = std::span(static_cast<uint8_t *>(control_data), static_cast<size_t>(length));
        const auto result = command == SCE_NETPS_CONTROL_WLAN_SCAN
            ? virtual_wifi::scan(buffer, ssid)
            : virtual_wifi::connect(buffer, ssid);
        switch (result) {
        case virtual_wifi::Result::invalid:
            LOG_WARN("NetPS: invalid WLAN {} request", command == SCE_NETPS_CONTROL_WLAN_SCAN ? "scan" : "connect");
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        case virtual_wifi::Result::unsupported:
            LOG_WARN("NetPS: unsupported WLAN {} options", command == SCE_NETPS_CONTROL_WLAN_SCAN ? "scan" : "connect");
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        case virtual_wifi::Result::unavailable:
            LOG_WARN("NetPS: requested virtual WLAN access point is unavailable");
            return NET_SYSCALL_RESULT(-SCE_NET_ENETUNREACH);
        case virtual_wifi::Result::success:
            break;
        }
        mark_control_output(0, static_cast<size_t>(length));
        if (command == SCE_NETPS_CONTROL_WLAN_CONNECT) {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            process_network_context->net->virtual_wifi_connected = true;
            process_network_context->net->active_guest_interface = NETPS_INTERFACE_INDEX_WIFI;
            process_network_context->net->switch_network_context(NETPS_INTERFACE_INDEX_WIFI);
        }
        break;
    }
    case SCE_NETPS_CONTROL_WLAN_DISCONNECT: {
        if (interface_index != NETPS_INTERFACE_INDEX_WIFI)
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        if (data || length != 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (process_network_context->net->virtual_wifi_connected && emuenv.cfg.current_config.pstv_mode
            && emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE
            && process_network_context->net->selected_guest_interface(true) == NETPS_INTERFACE_INDEX_WIFI) {
            process_network_context->net->active_guest_interface = NETPS_INTERFACE_INDEX_ETHERNET;
            process_network_context->net->switch_network_context(NETPS_INTERFACE_INDEX_ETHERNET);
        }
        process_network_context->net->virtual_wifi_connected = false;
        LOG_DEBUG_IF(log_enabled, "NetPS: virtual WLAN association disconnected");
        break;
    }
    case SCE_NETPS_CONTROL_WLAN_SIGNAL: {
        if (interface_index != NETPS_INTERFACE_INDEX_WIFI)
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        if (!data || length != 16)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        std::array<uint32_t, 4> signal{};
        std::memcpy(signal.data(), control_data, sizeof(signal));
        if (signal[0] != 0 || signal[1] != sizeof(signal))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            if (!process_network_context->net->virtual_wifi_connected)
                return NET_SYSCALL_RESULT(-SCE_NET_ENOTCONN);
        }
        signal[2] = static_cast<uint32_t>(-55);
        signal[3] = 80;
        std::memcpy(control_data, signal.data(), sizeof(signal));
        mark_control_output(0, sizeof(signal));
        break;
    }
    case SCE_NETPS_CONTROL_GET_SLEEP_COUNTS: {
        if (interface_index != -1 && !is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (length < 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const size_t capacity = static_cast<size_t>(length) / sizeof(NetPsSleepCount);
        if (capacity == 0)
            return NET_SYSCALL_RESULT(0);
        if (!data)
            return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
        const auto counts = emuenv.net.driver_activity.snapshot(capacity);
        if (!counts.empty())
            std::memcpy(control_data, counts.data(), counts.size() * sizeof(NetPsSleepCount));
        mark_control_output(0, counts.size() * sizeof(NetPsSleepCount));
        if (!commit_control_output())
            return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
        return NET_SYSCALL_RESULT(static_cast<int>(counts.size()));
    }
    case SCE_NETPS_CONTROL_GET_PROCESS_POLICY: {
        if (interface_index != -1 || !data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        int32_t process_id = 0;
        int32_t reserved = 0;
        std::memcpy(&process_id, control_data, sizeof(process_id));
        std::memcpy(&reserved, static_cast<const uint8_t *>(control_data) + sizeof(process_id), sizeof(reserved));
        if (reserved != 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const auto policy = emuenv.net.driver_activity.get_policy(process_id);
        if (!policy)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        std::memcpy(static_cast<uint8_t *>(control_data) + sizeof(process_id), &*policy, sizeof(*policy));
        mark_control_output(sizeof(process_id), sizeof(*policy));
        break;
    }
    case NET_DRIVER_CTL_GET_LINK: {
        if (interface_index != NETPS_INTERFACE_INDEX_ETHERNET)
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
            return NET_SYSCALL_RESULT(SCE_ERROR_ERRNO_ENOSYS);
        if (!data || length != static_cast<int>(sizeof(uint32_t)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const auto interfaces = net_utils::get_guest_interface_addresses(net_utils::get_all_assigned_addrs(),
            emuenv.cfg.ethernet_addr, emuenv.cfg.wifi_addr, emuenv.cfg.current_config.pstv_mode, emuenv.cfg.dolce_addr);
        const bool link_up = interfaces[0] && interfaces[0]->link_up;
        const uint32_t link_status = link_up ? NET_DRIVER_LINK_UP : 0;
        std::memcpy(control_data, &link_status, sizeof(link_status));
        mark_control_output(0, sizeof(link_status));
        break;
    }
    case SCE_NETPS_CONTROL_GET_DNS_CONFIG: {
        if (interface_index != -1 || !data || length < static_cast<int>(sizeof(SceNetPsDnsConfig)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const bool ethernet_mode = process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET;
        const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
        auto &net = *process_network_context->net;
        const char *interface_name = ethernet_mode ? "eth0" : "wlan0";
        initialize_host_network_context(emuenv, net, emuenv.kernel.mutex, host_address, interface_name);
        SceNetPsDnsConfig config{};
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            std::copy(net.dns_addresses.begin(), net.dns_addresses.end(), std::begin(config.dns_addresses));
            config.flags = net.dns_config_flags;
            if (!net.dns_config_subscribed) {
                config.flags |= 1;
                net.dns_config_subscribed = true;
            }
        }
        std::memcpy(control_data, &config, sizeof(config));
        mark_control_output(0, sizeof(config));
        LOG_INFO_IF(log_enabled, "sceNetSyscallControl GET_DNS_CONFIG primary={} secondary={} flags={}",
            config.dns_addresses[0], config.dns_addresses[1], config.flags);
        break;
    }
    case SCE_NETPS_CONTROL_SET_DNS_CONFIG: {
        if (interface_index != -1 || !data || length < static_cast<int>(sizeof(SceNetPsDnsConfig)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        SceNetPsDnsConfig config{};
        std::memcpy(&config, control_data, sizeof(config));
        auto &net = *process_network_context->net;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            std::copy(std::begin(config.dns_addresses), std::end(config.dns_addresses), net.dns_addresses.begin());
            net.dns_config_flags = config.flags;
            net.dns_config_initialized = true;
            net.dns_config_subscribed = false;
        }
        LOG_INFO_IF(log_enabled, "sceNetSyscallControl SET_DNS_CONFIG primary={} secondary={} flags={}",
            config.dns_addresses[0], config.dns_addresses[1], config.flags);
        LOG_DEBUG_IF(log_enabled, "NetCtl DHCP diagnostic: DNS configuration set by thread={} primary_present={} secondary_present={}",
            thread_id, config.dns_addresses[0] != 0, config.dns_addresses[1] != 0);
        break;
    }
    case SCE_NETPS_CONTROL_GET_CONNECTION_PARAM: {
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (!data || length < static_cast<int>(sizeof(SceNetPsConnectionParam)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        auto &net = *process_network_context->net;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const SceNetPsConnectionParam parameters{
            net.connect_timeout_seconds,
            net.auto_connect_enabled ? 1 : 0,
            net.idle_timeout_seconds,
            net.auto_connect_policy,
            net.loopback_requested ? 1 : 0,
        };
        std::memcpy(control_data, &parameters, sizeof(parameters));
        mark_control_output(0, sizeof(parameters));
        break;
    }
    case SCE_NETPS_CONTROL_GET_RANDOM: {
        if (interface_index != -1 || !data || length < static_cast<int>(sizeof(uint32_t)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        uint64_t random_value = 0;
        emuenv.kernel.random_numbers(std::span(&random_value, 1));

        std::memcpy(control_data, &random_value, sizeof(uint32_t));
        mark_control_output(0, sizeof(uint32_t));
        break;
    }
    case SCE_NETPS_CONTROL_TAKE_SENDERS: {
        if (interface_index != -1 || !data || length < 68)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        auto &pending_events = process_network_context->net->pending_control_events;
        for (size_t event_index = 0; event_index < pending_events.size(); ++event_index) {
            if (pending_events[event_index]) {
                LOG_INFO_IF(log_enabled, "sceNetSyscallControl pending control event index={} value={}",
                    event_index, pending_events[event_index]);
                break;
            }
        }
        std::memcpy(control_data, pending_events.data(), pending_events.size());
        mark_control_output(0, pending_events.size());
        pending_events.fill(0);
        break;
    }
    case SCE_NETPS_CONTROL_SOCKET_SUSPEND_POLICY: {
        if (interface_index != -1 || !data || length < static_cast<int>(sizeof(uint32_t)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        std::memcpy(&process_network_context->net->control_value, control_data, sizeof(uint32_t));
        break;
    }
    case SCE_NETPS_CONTROL_SET_TCP_MSS: {
        if (interface_index != -1 || !data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        std::array<uint32_t, 2> mss_limits{};
        std::memcpy(mss_limits.data(), control_data, sizeof(mss_limits));
        auto &net = *process_network_context->net;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            net.tcp_maxmss_to_advertise = mss_limits[0];
            net.tcp_maxmss_from_peer = mss_limits[1];
            for (const auto &entry : net.socks) {
                const auto &socket = entry.second;
                if (auto posix_socket = std::dynamic_pointer_cast<PosixSocket>(socket)) {
                    const int result = posix_socket->set_stack_tcp_mss_limits(mss_limits[0], mss_limits[1]);
                    if (result != 0) {
                        LOG_WARN("sceNetSyscallControl SET_TCP_MSS failed applying limits to a TCP socket: {}",
                            log_hex(result));
                        return NET_SYSCALL_RESULT(result);
                    }
                }
            }
        }
        break;
    }
    case SCE_NETPS_CONTROL_SET_CONNECTION_PARAM: {
        if (!data) {
            LOG_WARN("sceNetSyscallControl: invalid connection-parameter request interface {}, data {}, length {}",
                interface_index, static_cast<bool>(data), length);
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        }
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (length < static_cast<int>(sizeof(SceNetPsConnectionParam)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        SceNetPsConnectionParam parameters{};
        std::memcpy(&parameters, control_data, sizeof(parameters));
        if (parameters.idle_timeout_seconds < 0 || parameters.auto_connect_policy < -1 || parameters.auto_connect_policy > 99)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        LOG_INFO_IF(log_enabled, "sceNetSyscallControl SET_CONNECTION_PARAM connect_timeout={} auto_connect_enabled={} idle_timeout={} auto_connect_policy={} loopback_requested={}",
            parameters.connect_timeout_seconds, parameters.auto_connect_enabled,
            parameters.idle_timeout_seconds, parameters.auto_connect_policy,
            parameters.loopback_requested);

        auto &net = *process_network_context->net;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            if (parameters.connect_timeout_seconds != 0)
                net.connect_timeout_seconds = parameters.connect_timeout_seconds;
            if (parameters.idle_timeout_seconds != 0)
                net.idle_timeout_seconds = parameters.idle_timeout_seconds;
            net.auto_connect_policy = parameters.auto_connect_policy;
            net.loopback_requested = parameters.loopback_requested != 0;
            net.refresh_connection_state(true);
            update_pending_icm_connects(net);
        }
        break;
    }
    case SCE_NETPS_CONTROL_GET_PROMISCUOUS: {
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (!data || length < static_cast<int>(sizeof(SceNetPsPromiscuousParam)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const auto stats = process_network_context->net->get_interface_stats(false);
        const SceNetPsPromiscuousParam parameters{
            stats.promiscuous_enabled,
            stats.promiscuous_references,
        };
        std::memcpy(control_data, &parameters, sizeof(parameters));
        mark_control_output(0, sizeof(parameters));
        break;
    }
    case SCE_NETPS_CONTROL_SET_PROMISCUOUS: {
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (!data || length < static_cast<int>(sizeof(SceNetPsPromiscuousParam)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        SceNetPsPromiscuousParam parameters{};
        std::memcpy(&parameters, control_data, sizeof(parameters));
        auto &net = *process_network_context->net;
        int result = 0;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            result = net.update_interface_promiscuous(parameters.enabled, parameters.references);
            if (result >= 0) {
                const auto stats = net.get_interface_stats(false);
                auto &interface_flags = net.host_interface_flags[interface_index == NETPS_INTERFACE_INDEX_ETHERNET ? 0 : 1];
                if (stats.promiscuous_enabled)
                    interface_flags |= 0x00010000u;
                else
                    interface_flags &= ~0x00010000u;
                if (interface_index == process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE))
                    net.interface_flags = interface_flags;
            }
        }
        if (result < 0)
            return NET_SYSCALL_RESULT(result);
        break;
    }
    case SCE_NETPS_CONTROL_RESET_IDLE_TIME: {
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (!data || length < static_cast<int>(sizeof(uint32_t)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        uint32_t reserved = 0;
        std::memcpy(&reserved, control_data, sizeof(reserved));
        if (reserved != 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        process_network_context->net->reset_interface_idle_time();
        break;
    }
    case SCE_NETPS_CONTROL_TAKE_DRIVER_EVENTS: {
        if (!data || length < static_cast<int>(sizeof(SceNetPsDriverEventControl)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        SceNetPsDriverEventControl control{};
        std::memcpy(&control, control_data, sizeof(control));
        auto &driver_contexts = process_network_context->net->driver_contexts;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto driver_context = driver_contexts.find(interface_index);
        if (driver_context == driver_contexts.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        const auto callback = std::find_if(driver_context->second.callbacks.begin(),
            driver_context->second.callbacks.end(), [&control](const NetDriverCallback &entry) {
                return entry.callback_id != 0 && entry.callback_id == control.callback_id;
            });
        if (callback == driver_context->second.callbacks.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        control.events = callback->pending_events;
        control.error = driver_context->second.last_error;
        if (control.events || control.error) {
            LOG_DEBUG_IF(log_enabled, "NetPS: pid {} took driver event interface={} callback={} events={} error={}",
                *caller_process_id, interface_index, control.callback_id, control.events, control.error);
        }
        callback->pending_events = 0;
        std::memcpy(control_data, &control, sizeof(control));
        mark_control_output(0, sizeof(control));
        break;
    }
    case SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK: {
        if (!data || length < 8) {
            const auto result = NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
            LOG_INFO_IF(log_enabled, "sceNetSyscallControl command={} ({}) data={} length={} result={}",
                to_debug_str(emuenv.mem, SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK),
                log_hex(SCE_NETPS_CONTROL_REGISTER_DRIVER_CALLBACK), control_data, length, log_hex(result));
            return result;
        }

        int32_t callback_id = 0;
        int32_t clear_pending = 0;
        std::memcpy(&callback_id, control_data, sizeof(callback_id));
        std::memcpy(&clear_pending, static_cast<const uint8_t *>(control_data) + sizeof(callback_id), sizeof(clear_pending));
        if (callback_id <= 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        {
            auto &driver_contexts = process_network_context->net->driver_contexts;
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            auto &driver_context = driver_contexts[interface_index];
            auto &callbacks = driver_context.callbacks;
            if (process_network_context->net->network_context_interface == interface_index)
                driver_context.host_link_up = process_network_context->net->host_link_up;
            if (!register_net_driver_callback(callbacks, callback_id, clear_pending != 0)) {
                LOG_WARN("sceNetSyscallControl: driver callback table is full for interface {}, callback {}",
                    interface_index, callback_id);
                return NET_SYSCALL_RESULT(-SCE_NET_EEXIST);
            }

            const auto callback = std::find_if(callbacks.begin(), callbacks.end(), [callback_id](const NetDriverCallback &entry) {
                return entry.callback_id == callback_id;
            });
            LOG_DEBUG_IF(log_enabled, "NetPS: pid {} registered driver callback {} on interface {} (state {}, initial events {})",
                *caller_process_id, callback_id, interface_index, process_network_context->net->connection_state, callback->pending_events);
            LOG_INFO_IF(log_enabled, "sceNetSyscallControl registered driver callback interface={} callback={} initial_events={}",
                interface_index, callback_id, callback->pending_events);
        }
        start_host_link_monitor(emuenv, *process_network_context->net);
        break;
    }
    case SCE_NETPS_CONTROL_POST_EVENTS: {
        if (!data || length < static_cast<int>(sizeof(SceNetPsDriverEventControl)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        SceNetPsDriverEventControl control{};
        std::memcpy(&control, control_data, sizeof(control));
        auto &driver_contexts = process_network_context->net->driver_contexts;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto driver_context = driver_contexts.find(interface_index);
        if (driver_context == driver_contexts.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        const auto callback = std::find_if(driver_context->second.callbacks.begin(),
            driver_context->second.callbacks.end(), [&control](const NetDriverCallback &entry) {
                return entry.callback_id != 0 && entry.callback_id == control.callback_id;
            });
        if (callback == driver_context->second.callbacks.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        const uint64_t pending_events_before = callback->pending_events;
        callback->pending_events |= control.events;
        if (control.error)
            driver_context->second.last_error = control.error;
        update_pending_icm_connects(*process_network_context->net);
        LOG_DEBUG_IF(log_enabled, "sceNetSyscallControl POST_EVENTS interface={} callback={} events={} pending_before={} pending_after={} error={} connection_state={}",
            interface_index, control.callback_id, control.events, pending_events_before,
            callback->pending_events, control.error, process_network_context->net->connection_state);
        break;
    }
    case SCE_NETPS_CONTROL_UPDATE_CONNECTIONS: {
        if (!data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        int32_t error = 0;
        int32_t flags = 0;
        std::memcpy(&error, control_data, sizeof(error));
        std::memcpy(&flags, static_cast<const uint8_t *>(control_data) + sizeof(error), sizeof(flags));
        if (flags & ~1)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        auto &net = *process_network_context->net;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (flags & 1) {
            const bool update_pending = std::any_of(net.driver_contexts.begin(), net.driver_contexts.end(),
                [](const auto &entry) {
                    return std::any_of(entry.second.callbacks.begin(), entry.second.callbacks.end(),
                        [](const NetDriverCallback &callback) {
                            return (callback.pending_events & 0x01000000) != 0;
                        });
                });
            if (update_pending) {
                LOG_DEBUG_IF(log_enabled, "sceNetSyscallControl UPDATE_CONNECTIONS skipped interface={} pending event=0x01000000",
                    interface_index);
                break;
            }
        }

        const int previous_connection_state = net.connection_state;
        int updated = 0;
        const auto update_driver = [&net, error, &updated](NetDriverContext &driver) {
            switch (net.connection_state) {
            case 1:
                if (net.auto_connect_policy != -1) {
                    net.auto_connect_enabled = net.auto_connect_policy > 0;
                    net.connection_state = 2;
                }
                [[fallthrough]];
            case 2:
            case 3:
            case 4:
                driver.connection_error = error;
                ++updated;
                break;
            default:
                driver.connection_error = 0;
                break;
            }
        };

        if (interface_index == -1) {
            for (auto &[index, driver] : net.driver_contexts)
                update_driver(driver);
        } else {
            const auto driver = net.driver_contexts.find(interface_index);
            if (driver == net.driver_contexts.end())
                return NET_SYSCALL_RESULT(-SCE_NET_EIO);
            update_driver(driver->second);
        }

        net.refresh_connection_state(false, error == 0 || previous_connection_state != 4);
        update_pending_icm_connects(net);
        if (updated != 0 && (previous_connection_state == 1 || previous_connection_state == 2 || previous_connection_state == 3 || (previous_connection_state == 4 && (net.guest_interface_address_configured || (net.interface_alias_configured && net.interface_alias_address != 0 && net.interface_alias_address != 0xFFFFFFFF)))))
            emuenv.net.driver_activity.clear_counts();
        LOG_DEBUG_IF(log_enabled, "sceNetSyscallControl UPDATE_CONNECTIONS interface={} error={} flags={} previous_state={} state={} updated={}",
            interface_index, error, flags, previous_connection_state, net.connection_state, updated);
        break;
    }
    case SCE_NETPS_CONTROL_UNREGISTER_DRIVER_CALLBACK: {
        if (!data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        int32_t callback_id = 0;
        std::memcpy(&callback_id, control_data, sizeof(callback_id));
        auto &driver_contexts = process_network_context->net->driver_contexts;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto driver_context = driver_contexts.find(interface_index);
        if (driver_context == driver_contexts.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        auto &callbacks = driver_context->second.callbacks;
        if (callback_id <= 0 || !unregister_net_driver_callback(callbacks, callback_id))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);

        break;
    }
    case SCE_NETPS_CONTROL_GET_EMULATION: {
        if (!is_host_interface_index(interface_index))
            return NET_SYSCALL_RESULT(-SCE_NET_EIO);
        if (!data || length < static_cast<int>(sizeof(SceNetPsEmulationParam)))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const auto parameters = process_network_context->net->get_interface_emulation();
        std::memcpy(control_data, parameters.data(), parameters.size());
        mark_control_output(0, parameters.size());
        break;
    }
    case SCE_NETPS_CONTROL_SET_EMULATION: {
        if ((!is_host_interface_index(interface_index) && interface_index != SCE_NET_ERROR_ENODATA) || !data || length < static_cast<int>(sizeof(SceNetPsEmulationParam))) {
            LOG_WARN("sceNetSyscallControl: invalid driver-emulation request interface {}, data {}, length {}",
                interface_index, static_cast<bool>(data), length);
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        }

        SceNetPsEmulationParam parameters{};
        std::memcpy(&parameters, control_data, sizeof(parameters));
        if (parameters.version && ((parameters.version & 0xFF) > 4 || (parameters.version & 0xFF00) != 0x100)) {
            LOG_WARN("sceNetSyscallControl: unsupported driver-emulation version {:#x}", parameters.version);
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        }
        parameters.flags &= ~0x700u;
        if (parameters.option_number || (parameters.flags & ~1u) || parameters.reserved1 || std::any_of(std::begin(parameters.send), std::end(parameters.send), [](uint8_t value) { return value != 0; }) || std::any_of(std::begin(parameters.receive), std::end(parameters.receive), [](uint8_t value) { return value != 0; }) || std::any_of(std::begin(parameters.reserved), std::end(parameters.reserved), [](uint8_t value) { return value != 0; })) {
            LOG_WARN("sceNetSyscallControl: non-default driver emulation parameters are unsupported");
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        }

        parameters.current_version = 0;
        parameters.result = 0;
        if (!parameters.seed) {
            uint64_t random_value = 0;
            emuenv.kernel.random_numbers(std::span(&random_value, 1));
            std::memcpy(&parameters.seed, &random_value, sizeof(parameters.seed));
        }
        parameters.seed = 0;
        std::memcpy(control_data, &parameters, sizeof(parameters));
        mark_control_output(0, sizeof(parameters));
        std::array<uint8_t, sizeof(SceNetPsEmulationParam)> stored_parameters{};
        std::memcpy(stored_parameters.data(), &parameters, sizeof(parameters));
        process_network_context->net->set_interface_emulation(stored_parameters, parameters.seed);
        break;
    }
    case SCE_NETPS_CONTROL_SET_PROCESS_POLICY: {
        if (interface_index != -1 || !data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        int32_t process_id = 0;
        int32_t policy = 0;
        std::memcpy(&process_id, control_data, sizeof(process_id));
        std::memcpy(&policy, static_cast<const uint8_t *>(control_data) + sizeof(process_id), sizeof(policy));
        if (process_id != *caller_process_id)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        if (policy < 0 || (policy & ~3) != 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        process_network_context->net->process_policy = policy;
        emuenv.net.driver_activity.set_policy(process_id, policy);
        break;
    }
    case SCE_NETPS_CONTROL_GET_ERROR:
    case SCE_NETPS_CONTROL_SET_ERROR: {
        if (!data || length < 8)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        int32_t error = 0;
        int32_t selector = 0;
        std::memcpy(&error, control_data, sizeof(error));
        std::memcpy(&selector, static_cast<const uint8_t *>(control_data) + sizeof(error), sizeof(selector));
        auto &net = *process_network_context->net;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const bool thread_error = (selector & 1) != 0;

        if (command == SCE_NETPS_CONTROL_GET_ERROR) {
            if (thread_error) {
                const auto stored_error = net.thread_errors.find(thread_id);
                error = stored_error == net.thread_errors.end() ? 0 : stored_error->second;
            } else {
                error = net.process_error;
            }
            std::memcpy(control_data, &error, sizeof(error));
            mark_control_output(0, sizeof(error));
        } else {
            if (thread_error)
                net.thread_errors[thread_id] = error;
            else
                net.process_error = error;
        }

        LOG_INFO_IF(log_enabled, "sceNetSyscallControl command={} ({}) scope={} error={}",
            to_debug_str(emuenv.mem, static_cast<SceNetPsControlCommand>(command)), log_hex(command),
            thread_error ? "thread" : "process", log_hex(error));
        break;
    }
    case SCE_NETPS_CONTROL_GET_THREAD_MODE:
    case SCE_NETPS_CONTROL_SET_THREAD_MODE: {
        if (!data || length < 12)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        int32_t target_thread_id = 0;
        int32_t mode = 0;
        std::memcpy(&target_thread_id, control_data, sizeof(target_thread_id));
        std::memcpy(&mode, static_cast<const uint8_t *>(control_data) + 8, sizeof(mode));
        const auto target_process_id = emuenv.kernel.get_thread_process_id(target_thread_id);
        if (!target_process_id || *target_process_id != *caller_process_id)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        auto &thread_modes = process_network_context->net->thread_modes;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (command == SCE_NETPS_CONTROL_GET_THREAD_MODE) {
            const auto thread_mode = thread_modes.find(target_thread_id);
            if (thread_mode == thread_modes.end())
                return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
            std::memcpy(static_cast<uint8_t *>(control_data) + 8, &thread_mode->second, sizeof(thread_mode->second));
            mark_control_output(8, sizeof(thread_mode->second));
        } else {
            thread_modes[target_thread_id] = mode;
        }
        break;
    }
    default:
        LOG_WARN("sceNetSyscallControl: unsupported interface {}, command={} ({}), length {}",
            interface_index, to_debug_str(emuenv.mem, static_cast<SceNetPsControlCommand>(command)),
            log_hex(command), length);
        return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
    }
    if (!commit_control_output())
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(0);
}

EXPORT(int, sceNetSyscallDescriptorClose, int descriptor_id) {
    TRACY_FUNC(sceNetSyscallDescriptorClose, descriptor_id);
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    auto &process_net = *process_network_context->net;
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    return NET_SYSCALL_RESULT(process_net.descriptors.erase(descriptor_id) ? 0 : -SCE_NET_EBADF);
}

EXPORT(int, sceNetSyscallDescriptorCreate, Ptr<const char> name, int flags) {
    TRACY_FUNC(sceNetSyscallDescriptorCreate, name, flags);
    if (!name || flags != 0)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;

    std::array<char, 32> name_buffer{};
    bool terminated = false;
    for (size_t index = 0; index < name_buffer.size(); ++index) {
        const auto address = name.address() + static_cast<Address>(index);
        if (!is_valid_addr_len(mem, address, 1)
            || !read_guest_memory(mem, address, &name_buffer[index], 1))
            return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
        if (name_buffer[index] == '\0') {
            terminated = true;
            break;
        }
    }
    if (!terminated)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    auto &process_net = *process_network_context->net;
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    const int descriptor_id = process_net.resolver_id > 0 && !process_net.descriptors.contains(process_net.resolver_id)
        ? process_net.resolver_id
        : ++process_net.next_id;
    process_net.descriptors.emplace(descriptor_id, NetDescriptor{ name_buffer.data(), {} });
    return NET_SYSCALL_RESULT(descriptor_id);
}

EXPORT(int, sceNetSyscallDescriptorCtl, int descriptor_id, int operation, int socket_id, Ptr<void> info) {
    TRACY_FUNC(sceNetSyscallDescriptorCtl, descriptor_id, operation, socket_id, info);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;

    std::array<uint32_t, 4> system{};
    if (info && (!is_valid_addr_len(mem, info.address(), sizeof(system)) || !read_guest_memory(mem, info.address(), system.data(), sizeof(system))))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);

    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    auto &process_net = *process_network_context->net;
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    const auto descriptor = process_net.descriptors.find(descriptor_id);
    if (descriptor == process_net.descriptors.end())
        return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
    if (!process_net.socks.contains(socket_id))
        return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
    if (info && system[2] != static_cast<uint32_t>(socket_id))
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    auto &entries = descriptor->second.entries;
    switch (operation) {
    case SCE_NET_EPOLL_CTL_ADD:
    case SCE_NETPS_DESCRIPTOR_CTL_WATCH: {
        if (entries.contains(socket_id))
            return NET_SYSCALL_RESULT(-SCE_NET_EEXIST);
        NetDescriptorEntry entry{};
        if (info) {
            entry.system = system;
            entry.has_system = true;
        }
        entry.watch = operation == SCE_NETPS_DESCRIPTOR_CTL_WATCH;
        entries.emplace(socket_id, entry);
        break;
    }
    case SCE_NET_EPOLL_CTL_MOD: {
        const auto entry = entries.find(socket_id);
        if (entry == entries.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
        if (info) {
            entry->second.system = system;
            entry->second.has_system = true;
        }
        break;
    }
    case SCE_NET_EPOLL_CTL_DEL:
        if (info)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        if (entries.erase(socket_id) == 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
        break;
    default:
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    }

    return NET_SYSCALL_RESULT(0);
}

EXPORT(int, sceNetSyscallDumpAbort) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetSyscallDumpClose) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetSyscallDumpCreate) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetSyscallDumpRead) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetSyscallEpollAbort, int eid, int flags) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetEpollAbort, eid, flags));
}

EXPORT(int, sceNetSyscallEpollClose, int eid) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetEpollDestroy, eid));
}

EXPORT(int, sceNetSyscallEpollCreate, Ptr<const char> name, int flags) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetEpollCreate, name, flags));
}

EXPORT(int, sceNetSyscallEpollCtl, int eid, SceNetEpollControlFlag op, int id, Ptr<SceNetEpollEvent> ev) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;
    if (ev && !is_valid_addr_len(mem, ev.address(), sizeof(SceNetEpollEvent)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetEpollControl, eid, op, id, ev));
}

EXPORT(int, sceNetSyscallEpollWait, Ptr<SceNetSyscallEpollWaitParameter> param) {
    if (!param)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallEpollWaitParameter)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallEpollWaitParameter arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (!arguments.timeout || arguments.maxevents < 0)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    if (!is_valid_addr_len(mem, arguments.timeout.address(), sizeof(int)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    int timeout = 0;
    if (!read_guest_memory(mem, arguments.timeout.address(), &timeout, sizeof(timeout)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const size_t event_bytes = static_cast<size_t>(arguments.maxevents) * sizeof(SceNetEpollEvent);
    if (event_bytes > std::numeric_limits<uint32_t>::max())
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    if (arguments.maxevents > 0 && (!arguments.events || !is_valid_addr_len(mem, arguments.events.address(), static_cast<uint32_t>(event_bytes))))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const auto started = std::chrono::steady_clock::now();
    const int result = CALL_EXPORT(sceNetEpollWait, arguments.eid, arguments.events, arguments.maxevents, timeout);
    if (result >= 0) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
        const int remaining = timeout <= 0 ? timeout : result == 0 ? 0
                                                                   : static_cast<int>(std::max<int64_t>(0, timeout - elapsed));
        if (!write_guest_memory(mem, arguments.timeout.address(), &remaining, sizeof(remaining)))
            return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    }
    return NET_SYSCALL_RESULT(result);
}

EXPORT(int, sceNetSyscallGetIfList, Ptr<SceNetPsInterfaceInfo> list, int count) {
    TRACY_FUNC(sceNetSyscallGetIfList, list, count);
    if (count < 0)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    const auto caller_pid = caller_process_id.value_or(-1);

    const auto assigned_addresses = net_utils::get_all_assigned_addrs();
    const bool ethernet_mode = emuenv.cfg.current_config.pstv_mode;
    auto ethernet_index = emuenv.cfg.ethernet_addr;
    auto wifi_index = emuenv.cfg.wifi_addr;
    const auto interface_addresses = net_utils::get_guest_interface_addresses(
        assigned_addresses, ethernet_index, wifi_index, ethernet_mode, emuenv.cfg.dolce_addr);
    const int available_interface_count = 1 + static_cast<int>(interface_addresses[0].has_value()) + static_cast<int>(interface_addresses[1].has_value());
    if (!list)
        return NET_SYSCALL_RESULT(available_interface_count);
    if (count == 0)
        return NET_SYSCALL_RESULT(0);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;
    const uint64_t requested_size = static_cast<uint64_t>(count) * sizeof(SceNetPsInterfaceInfo);
    if (requested_size > std::numeric_limits<uint32_t>::max())
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const auto list_size = static_cast<uint32_t>(requested_size);

    std::array<SceNetPsInterfaceInfo, 3> interfaces{};
    int returned_interfaces = 0;
    SceNetPsInterfaceInfo loopback{};
    std::memcpy(loopback.name, "lo0", 3);
    loopback.interface_index = NETPS_INTERFACE_INDEX_LOOPBACK;
    loopback.flags = 0x49;
    loopback.mtu = 16384;
    loopback.driver_mtu = 16384;
    loopback.addresses[0].address = htonl(0x7F000001);
    loopback.addresses[0].subnet_mask = htonl(0xFF000000);
    interfaces[returned_interfaces++] = loopback;

    if (returned_interfaces < count && (interface_addresses[0] || interface_addresses[1])) {
        const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
        if (!process_network_context)
            return NET_SYSCALL_RESULT(process_network_context.error());

        auto &net = *process_network_context->net;
        std::array<uint32_t, 2> host_interface_flags{};
        std::array<uint32_t, 2> interface_mtu{};
        int32_t idle_timeout_seconds = 0;
        int32_t auto_connect_policy = 0;
        int32_t connection_state = 0;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            host_interface_flags = net.host_interface_flags;
            interface_mtu = net.interface_mtu;
            idle_timeout_seconds = net.idle_timeout_seconds;
            auto_connect_policy = net.auto_connect_policy;
            connection_state = net.connection_state;
        }
        const auto stats = net.get_interface_stats(auto_connect_policy > 0);
        const auto active_interface = net.selected_guest_interface(ethernet_mode, ethernet_index != net_utils::NO_NETWORK_INTERFACE);
        const auto append_host_interface = [&](const net_utils::AssignedAddr &host_address,
                                               const char *interface_name,
                                               uint32_t interface_index,
                                               uint32_t driver_type) -> int {
            SceNetPsInterfaceInfo info{};
            std::memcpy(info.name, interface_name, std::strlen(interface_name));
            info.interface_index = interface_index;
            info.driver_type = driver_type;
            info.mtu = interface_mtu[driver_type == 1 ? 0 : 1];
            info.driver_mtu = 1500;
            const uint32_t interface_flags = host_interface_flags[driver_type == 1 ? 0 : 1];
            info.flags = interface_flags;
            if (!host_address.link_up)
                info.flags &= ~0x40u;
            info.link_status = host_address.link_up ? 1 : 0;
            const bool is_active_interface = interface_index == static_cast<uint32_t>(active_interface);
            info.connection_state = is_active_interface ? connection_state : (auto_connect_policy > 0 ? 4 : 0);
            info.private_controls[2] = static_cast<uint32_t>(idle_timeout_seconds);
            info.private_controls[3] = static_cast<uint32_t>(auto_connect_policy);

            if (is_active_interface) {
                info.idle_seconds = stats.idle_seconds;
                std::copy(stats.tx_counters.begin(), stats.tx_counters.end(), std::begin(info.tx_counters));
                std::copy(stats.rx_counters.begin(), stats.rx_counters.end(), std::begin(info.rx_counters));
                std::copy(stats.software_tx_counters.begin(), stats.software_tx_counters.end(),
                    std::begin(info.software_tx_counters));
                std::copy(stats.software_rx_counters.begin(), stats.software_rx_counters.end(),
                    std::begin(info.software_rx_counters));
                info.emulation_seed_present = stats.emulation_seed_present;
                info.promiscuous_controls[0] = stats.promiscuous_enabled;
                info.promiscuous_controls[1] = stats.promiscuous_references;
                info.uptime_seconds = stats.uptime_seconds;
                info.generation = stats.generation;
            }

            uint32_t address = 0;
            uint32_t subnet_mask = 0;
            if (parse_ipv4_address(host_address.addr, address) && parse_ipv4_address(host_address.netMask, subnet_mask)) {
                const uint32_t broadcast = htonl(ntohl(address) | ~ntohl(subnet_mask));
                const size_t address_index = (ntohl(address) >> 16) == 0xA9FE ? 1 : 0;
                auto &record = info.addresses[address_index];
                record.address = address;
                record.subnet_mask = subnet_mask;
                record.broadcast_address = broadcast;
                record.broadcast_address_copy = broadcast;
            } else {
                LOG_WARN("sceNetSyscallGetIfList: invalid IPv4 address or netmask for {}: {}/{}",
                    interface_name, host_address.addr, host_address.netMask);
            }

            std::array<uint8_t, 6> hardware_address = host_address.hardware_address;
            if (!host_address.has_hardware_address) {
                const auto queried_hardware_address = net_utils::get_interface_hardware_address(host_address.name);
                if (queried_hardware_address) {
                    hardware_address = *queried_hardware_address;
                } else {
                    hardware_address = make_guest_hardware_address(host_address, interface_name);
                    LOG_WARN_ONCE("sceNetSyscallGetIfList: host interface {} has no hardware address; exposing a locally administered guest MAC for {}",
                        host_address.name, interface_name);
                }
            }
            std::copy(hardware_address.begin(), hardware_address.end(), std::begin(info.hardware_address.data));

            interfaces[returned_interfaces++] = info;
            return 0;
        };

        if (interface_addresses[0] && returned_interfaces < count) {
            const int result = append_host_interface(*interface_addresses[0], "eth0",
                NETPS_INTERFACE_INDEX_ETHERNET, 1);
            if (result < 0)
                return NET_SYSCALL_RESULT(result);
        }
        if (interface_addresses[1] && returned_interfaces < count) {
            const int result = append_host_interface(*interface_addresses[1], "wlan0",
                NETPS_INTERFACE_INDEX_WIFI, 2);
            if (result < 0)
                return NET_SYSCALL_RESULT(result);
        }
    }

    const auto returned_size = static_cast<uint32_t>(returned_interfaces * sizeof(SceNetPsInterfaceInfo));
    if (!write_guest_memory_padded(mem, list.address(), interfaces.data(), returned_size, list_size))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);

    return NET_SYSCALL_RESULT(returned_interfaces);
}

EXPORT(int, sceNetSyscallGetSockinfo, int sid, Ptr<SceNetSockInfo> info, int capacity, int flags) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    const MemState &mem = process_network_context->thread->cpu->mem;
    if (info && capacity > 0) {
        const auto record_capacity = static_cast<size_t>(capacity);
        if (record_capacity > std::numeric_limits<uint32_t>::max() / sizeof(SceNetSockInfo))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        if (!is_valid_addr_len(mem, info.address(), static_cast<uint32_t>(record_capacity * sizeof(SceNetSockInfo))))
            return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    }
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetGetSockInfo, sid, info, capacity, flags));
}

EXPORT(int, sceNetSyscallGetpeername, int sid, Ptr<SceNetSockaddr> name, Ptr<unsigned int> namelen) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());
    const MemState &mem = process_network_context->thread->cpu->mem;
    if (name && !is_valid_addr_len(mem, name.address(), sizeof(SceNetSockaddr)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (namelen && !is_valid_addr_len(mem, namelen.address(), sizeof(unsigned int)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetGetpeername, sid, name, namelen));
}

EXPORT(int, sceNetSyscallGetsockname, int sid, Ptr<SceNetSockaddr> name, Ptr<unsigned int> namelen) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());
    const MemState &mem = process_network_context->thread->cpu->mem;
    if (name && !is_valid_addr_len(mem, name.address(), sizeof(SceNetSockaddr)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (namelen && !is_valid_addr_len(mem, namelen.address(), sizeof(unsigned int)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetGetsockname, sid, name, namelen));
}

EXPORT(int, sceNetSyscallGetsockopt, Ptr<SceNetSyscallGetsockoptParam> param) {
    if (!param) {
        const auto result = NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        LOG_INFO_IF(log_enabled, "sceNetSyscallGetsockopt param=<null> result={}", log_hex(result));
        return result;
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        const auto result = NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        LOG_INFO_IF(log_enabled, "sceNetSyscallGetsockopt thread unavailable result={}", log_hex(result));
        return result;
    }
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallGetsockoptParam)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallGetsockoptParam arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (!arguments.optval || !arguments.optlen)
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    uint32_t optlen_before = 0;
    if (!is_valid_addr_len(mem, arguments.optlen.address(), sizeof(optlen_before)) || !read_guest_memory(mem, arguments.optlen.address(), &optlen_before, sizeof(optlen_before)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const bool optlen_readable = static_cast<bool>(arguments.optlen);
    if (arguments.optval && optlen_readable && !is_valid_addr_len(mem, arguments.optval.address(), optlen_before))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const auto result = NET_SYSCALL_RESULT(CALL_EXPORT(sceNetGetsockopt, arguments.sid, arguments.level, arguments.optname,
        arguments.optval, arguments.optlen));

    uint32_t optlen_after = 0;
    const bool optlen_after_readable = arguments.optlen && read_guest_memory(mem, arguments.optlen.address(), &optlen_after, sizeof(optlen_after));
    int optval_word = 0;
    std::string optval_log;
    if (!arguments.optval)
        optval_log = "<null>";
    else if (!optlen_readable)
        optval_log = "<unreadable optlen>";
    else if (result < 0)
        optval_log = "<not returned>";
    else if (!optlen_after_readable || optlen_after < sizeof(optval_word))
        optval_log = "<short>";
    else if (read_guest_memory(mem, arguments.optval.address(), &optval_word, sizeof(optval_word)))
        optval_log = log_hex(optval_word);
    else
        optval_log = "<unreadable>";

    LOG_INFO_IF(log_enabled, "sceNetSyscallGetsockopt sid={} level={} optname={} optval[0:4]={} optlen={} result={}",
        arguments.sid, log_hex(static_cast<int>(arguments.level)), log_hex(static_cast<int>(arguments.optname)),
        optval_log, optlen_after_readable ? std::to_string(optlen_after) : "<unreadable>", log_hex(result));
    return result;
}

EXPORT(int, sceNetSyscallIcmConnect, int socket, int flags) {
    TRACY_FUNC(sceNetSyscallIcmConnect, socket, flags);
    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    const auto caller_pid = caller_process_id.value_or(-1);
    LOG_INFO_IF(log_enabled, "sceNetSyscallIcmConnect called pid={} socket={} flags={}", caller_pid, socket, log_hex(flags));
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    auto &net = *process_network_context->net;
    const bool ethernet_mode = net.selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET;
    const auto interface_index = ethernet_mode ? NETPS_INTERFACE_INDEX_ETHERNET : NETPS_INTERFACE_INDEX_WIFI;
    NetState *driver_net = &net;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (net.socks.find(socket) == net.socks.end())
            return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
        driver_net = &select_icm_driver_state(net, emuenv.net, interface_index);
    }

    const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
    const char *interface_name = ethernet_mode ? "eth0" : "wlan0";
    const bool host_context_initialized = initialize_host_network_context(
        emuenv, *driver_net, emuenv.kernel.mutex, host_address, interface_name);

    std::unique_lock<std::mutex> lock(emuenv.kernel.mutex);

    const auto socket_entry = net.socks.find(socket);
    if (socket_entry == net.socks.end())
        return NET_SYSCALL_RESULT(-SCE_NET_EBADF);
    const auto sock = socket_entry->second;

    if (!host_context_initialized)
        return NET_SYSCALL_RESULT(-SCE_NET_ENETDOWN);
    driver_net->refresh_connection_state();
    const auto host_address_text = host_address ? host_address->addr : std::string("unavailable");
    LOG_DEBUG_IF(log_enabled, "sceNetSyscallIcmConnect host_context={} interface={} address={} state={} flags={} dns_initialized={}",
        host_context_initialized, interface_name, host_address_text, driver_net->connection_state,
        log_hex(static_cast<int>(driver_net->interface_flags)), driver_net->dns_config_initialized);
    const auto connection_state = driver_net->connection_state;
    const bool may_request_auto_connect = !(sock->sce_options & (SCE_NET_SO_OPTION_10000 | SCE_NET_SO_OPTION_20000)) && (connection_state == 1 || connection_state == 4 || (connection_state == 0 && driver_net->auto_connect_policy == -1));
    bool auto_connect_requested = false;

    auto selected_driver = driver_net->driver_contexts.find(interface_index);
    if (selected_driver != driver_net->driver_contexts.end() && std::none_of(selected_driver->second.callbacks.begin(), selected_driver->second.callbacks.end(), [](const NetDriverCallback &callback) { return callback.callback_id != 0; }))
        selected_driver = driver_net->driver_contexts.end();
    if (may_request_auto_connect && selected_driver != driver_net->driver_contexts.end()) {
        auto_connect_requested = true;
        if (caller_process_id)
            emuenv.net.driver_activity.record(*caller_process_id, net.process_policy);
        if (connection_state != 1)
            selected_driver->second.connection_error = 0;
        sock->sce_icm_flags = (sock->sce_icm_flags & ~(SCE_NETPS_SOCKET_CONNECTED | SCE_NETPS_SOCKET_ERROR_NOTICE)) | SCE_NETPS_SOCKET_CONNECTING;
        sock->sce_icm_error = 0;
        sock->sce_icm_driver_index = selected_driver->first;
        std::erase_if(driver_net->pending_icm_sockets, [&sock](const std::weak_ptr<Socket> &pending) {
            const auto existing = pending.lock();
            return !existing || existing == sock || !(existing->sce_icm_flags & SCE_NETPS_SOCKET_CONNECTING);
        });
        driver_net->pending_icm_sockets.emplace_back(sock);
        if (connection_state != 0 && driver_net->auto_connect_policy != -1) {
            driver_net->auto_connect_enabled = driver_net->auto_connect_policy > 0;
            driver_net->connection_state = 1;
        }
        const uint64_t event = connection_state == 0 ? 0x08000000ull : 0x01000000ull;
        const auto callbacks = queue_net_driver_events(selected_driver->second.callbacks, event);
        LOG_DEBUG("NetPS: pid {} queued auto-connect driver event {} on interface {}",
            caller_pid, log_hex(static_cast<uint32_t>(event)), selected_driver->first);
        if (!(flags & SCE_NET_MSG_DONTWAIT))
            ++sock->sce_icm_waiters;
        lock.unlock();
        notify_net_driver_callbacks(emuenv, callbacks, static_cast<uint32_t>(event));
        lock.lock();

        if (flags & SCE_NET_MSG_DONTWAIT)
            return NET_SYSCALL_RESULT(0);

        const auto connected_or_failed = [driver_net, &sock] {
            if (driver_net->connection_state == 3 || (sock->sce_icm_flags & (SCE_NETPS_SOCKET_CONNECTED | SCE_NETPS_SOCKET_ERROR_NOTICE)))
                return true;
            const auto driver = driver_net->driver_contexts.find(sock->sce_icm_driver_index.load());
            return driver != driver_net->driver_contexts.end() && (driver->second.connection_error != 0 || driver->second.last_error != 0);
        };

        bool completed = false;
        lock.unlock();
        {
            ThreadHostWait host_wait(process_network_context->thread);
            lock.lock();
            if (driver_net->connect_timeout_seconds < 0) {
                driver_net->auto_connect_cond_var.wait(lock, connected_or_failed);
                completed = true;
            } else {
                completed = driver_net->auto_connect_cond_var.wait_for(
                    lock,
                    std::chrono::seconds(driver_net->connect_timeout_seconds), connected_or_failed);
            }
            lock.unlock();
        }
        lock.lock();
        --sock->sce_icm_waiters;

        if (!completed) {
            sock->sce_icm_flags &= ~SCE_NETPS_SOCKET_CONNECTING;
            sock->sce_icm_driver_index = -1;
            return NET_SYSCALL_RESULT(-SCE_NET_ETIMEDOUT);
        }
        if ((sock->sce_icm_flags & SCE_NETPS_SOCKET_ERROR_NOTICE) && sock->sce_icm_error != 0) {
            sock->sce_icm_flags &= ~SCE_NETPS_SOCKET_CONNECTING;
            sock->sce_icm_driver_index = -1;
            return NET_SYSCALL_RESULT(sock->sce_icm_error);
        }
        const auto driver_error = driver_net->driver_contexts.find(sock->sce_icm_driver_index.load());
        if (driver_error != driver_net->driver_contexts.end() && (driver_error->second.connection_error != 0 || driver_error->second.last_error != 0)) {
            sock->sce_icm_flags &= ~SCE_NETPS_SOCKET_CONNECTING;
            sock->sce_icm_error = driver_error->second.connection_error != 0 ? driver_error->second.connection_error : driver_error->second.last_error;
            sock->sce_icm_driver_index = -1;
            return NET_SYSCALL_RESULT(sock->sce_icm_error);
        }
        driver_net->refresh_connection_state();
        if (driver_net->connection_state != 3) {
            sock->sce_icm_flags &= ~SCE_NETPS_SOCKET_CONNECTING;
            sock->sce_icm_driver_index = -1;
            return NET_SYSCALL_RESULT(-SCE_NET_ENETDOWN);
        }
    }

    sock->sce_icm_flags = (sock->sce_icm_flags & ~SCE_NETPS_SOCKET_CONNECTING) | SCE_NETPS_SOCKET_CONNECTED;
    sock->sce_icm_error = 0;
    sock->sce_icm_driver_index = -1;
    if (!auto_connect_requested)
        wakeup_epolls(net, sock);

    return NET_SYSCALL_RESULT(0);
}

EXPORT(int, sceNetSyscallIoctl, int sid, uint32_t command, Ptr<void> data) {
    TRACY_FUNC(sceNetSyscallIoctl, sid, command, data);
    LOG_INFO_IF(log_enabled, "sceNetSyscallIoctl called sid={} request={} ({}) data={}", sid,
        to_debug_str(emuenv.mem, static_cast<SceNetPsIoctlCommand>(command)), log_hex(command), log_hex(data.address()));
    if (!data)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return NET_SYSCALL_RESULT(process_network_context.error());

    MemState &net_mem = process_network_context->thread->cpu->mem;
    const uint32_t data_size = (command >> 16) & 0x1FFF;
    if (!is_valid_addr_len(net_mem, data.address(), data_size))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    std::vector<uint8_t> ioctl_buffer(data_size);
    if (data_size > 0 && !read_guest_memory(net_mem, data.address(), ioctl_buffer.data(), ioctl_buffer.size()))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    void *ioctl_data = ioctl_buffer.data();
    const auto write_ioctl_data = [&](size_t size) {
        return size <= ioctl_buffer.size()
            && write_guest_memory(net_mem, data.address(), ioctl_buffer.data(), size);
    };

    auto sock = lock_and_find(sid, process_network_context->net->socks, emuenv.kernel.mutex);
    if (!sock)
        return NET_SYSCALL_RESULT(-SCE_NET_EBADF);

    const auto is_virtual_interface = [&](const char *name) {
        if (std::strncmp(name, "eth0", 16) == 0 || std::strncmp(name, "wlan0", 16) == 0 || std::strncmp(name, "lo0", 16) == 0)
            return true;

        char requested_name[17]{};
        std::memcpy(requested_name, name, 16);
        LOG_WARN("sceNetSyscallIoctl: virtual interface does not match request '{}'; expected lo0, eth0, or wlan0",
            requested_name);
        return false;
    };

    switch (command) {
    case SCE_NETPS_IOCTL_GET_IF_FLAGS:
    case SCE_NETPS_IOCTL_SET_IF_FLAGS: {
        if (data_size < sizeof(SceNetPsIfreq))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        auto *request = static_cast<SceNetPsIfreq *>(ioctl_data);
        if (!is_virtual_interface(request->name))
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        const bool loopback = std::strncmp(request->name, "lo0", 16) == 0;
        const bool ethernet_interface = std::strncmp(request->name, "eth0", 16) == 0;
        const auto interface_index = ethernet_interface ? NETPS_INTERFACE_INDEX_ETHERNET : NETPS_INTERFACE_INDEX_WIFI;
        const size_t host_flags_index = ethernet_interface ? 0 : 1;
        const bool active_interface = ethernet_interface == (process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET);
        if (!loopback && active_interface) {
            const auto host_address = get_selected_host_address(emuenv, ethernet_interface);
            initialize_host_network_context(emuenv, *process_network_context->net, emuenv.kernel.mutex,
                host_address, request->name);
        }

        switch (command) {
        case SCE_NETPS_IOCTL_GET_IF_FLAGS: {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            request->value.flags = loopback
                ? process_network_context->net->loopback_interface_flags
                : process_network_context->net->host_interface_flags[host_flags_index];
            if (ethernet_interface && emuenv.cfg.ethernet_addr == net_utils::NO_NETWORK_INTERFACE)
                request->value.flags &= ~0x40u;
            LOG_INFO_IF(log_enabled, "sceNetSyscallIoctl get interface flags sid={} interface={} flags={}",
                sid, request->name, log_hex(static_cast<int>(request->value.flags)));
            if (!write_ioctl_data(sizeof(*request)))
                return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
            return NET_SYSCALL_RESULT(0);
        }
        case SCE_NETPS_IOCTL_SET_IF_FLAGS: {
            auto &flags = loopback
                ? process_network_context->net->loopback_interface_flags
                : process_network_context->net->host_interface_flags[host_flags_index];
            const uint32_t requested_flags = request->value.flags;
            uint32_t stored_flags = 0;
            uint32_t driver_event = 0;
            std::array<int32_t, 3> callbacks{};
            {
                const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
                flags = (flags & 0x00018F52) | (request->value.flags & 0xFFFE70AD);
                if (!loopback) {
                    auto &driver = process_network_context->net->driver_contexts[interface_index];
                    const bool up = (flags & 1) != 0;
                    driver_event = update_net_driver_open_state(driver.opened, up);
                    if (!ethernet_interface && !up) {
                        if (process_network_context->net->virtual_wifi_connected && emuenv.cfg.current_config.pstv_mode
                            && emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE
                            && process_network_context->net->selected_guest_interface(true) == NETPS_INTERFACE_INDEX_WIFI) {
                            process_network_context->net->active_guest_interface = NETPS_INTERFACE_INDEX_ETHERNET;
                            process_network_context->net->switch_network_context(NETPS_INTERFACE_INDEX_ETHERNET);
                        }
                        process_network_context->net->virtual_wifi_connected = false;
                    }
                    if (ethernet_interface) {
                        if (up && emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE)
                            flags |= 0x40;
                        else
                            flags &= ~0x40u;
                    }
                    if (driver_event != 0)
                        callbacks = queue_net_driver_events(driver.callbacks, driver_event);
                }
                stored_flags = flags;
                if (!loopback && interface_index == process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE)) {
                    auto &net = *process_network_context->net;
                    net.interface_flags = flags;
                    net.refresh_connection_state();
                    net.set_interface_active(net.host_link_up && (net.interface_flags & 0x41) == 0x41);
                    update_pending_icm_connects(net);
                }
            }
            if (driver_event != 0) {
                LOG_DEBUG_IF(log_enabled, "NetPS: interface {} driver event {}", request->name, log_hex(driver_event));
                notify_net_driver_callbacks(emuenv, callbacks, driver_event);
            }
            LOG_INFO_IF(log_enabled, "sceNetSyscallIoctl set interface flags sid={} interface={} requested={} stored={}",
                sid, request->name, log_hex(static_cast<int>(requested_flags)), log_hex(static_cast<int>(stored_flags)));
            LOG_DEBUG_IF(log_enabled, "NetPS: interface {} flags set to {}", request->name, log_hex(static_cast<int>(stored_flags)));
            return NET_SYSCALL_RESULT(0);
        }
        default:
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        }
    }
    case SCE_NETPS_IOCTL_SET_IF_MTU: {
        if (data_size < sizeof(SceNetPsIfreq))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const auto *request = static_cast<const SceNetPsIfreq *>(ioctl_data);
        if (!is_virtual_interface(request->name))
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        if (std::strncmp(request->name, "lo0", 16) == 0)
            return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
        if (request->value.mtu > 1500)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const bool ethernet_interface = std::strncmp(request->name, "eth0", 16) == 0;
        const size_t interface_mtu_index = ethernet_interface ? 0 : 1;
        const uint32_t mtu = request->value.mtu;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            auto &interface_mtu = process_network_context->net->interface_mtu[interface_mtu_index];
            interface_mtu = mtu;
        }
        return NET_SYSCALL_RESULT(0);
    }
    case SCE_NETPS_IOCTL_SET_IF_ADDRESS: {
        if (data_size < sizeof(SceNetPsIfreq))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const auto *request = static_cast<const SceNetPsIfreq *>(ioctl_data);
        if (!is_virtual_interface(request->name))
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        if (request->value.address.sin_family != 0 && request->value.address.sin_family != AF_INET)
            return NET_SYSCALL_RESULT(-SCE_NET_EAFNOSUPPORT);
        if (std::strncmp(request->name, "lo0", 16) == 0)
            return NET_SYSCALL_RESULT(0);

        auto &net = *process_network_context->net;
        const uint32_t requested_address = request->value.address.sin_family == AF_INET
            ? request->value.address.sin_addr.s_addr
            : 0;
        const bool ethernet_mode = std::strncmp(request->name, "eth0", 16) == 0;
        if (ethernet_mode && !emuenv.cfg.current_config.pstv_mode)
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        const auto requested_interface = ethernet_mode ? NETPS_INTERFACE_INDEX_ETHERNET : NETPS_INTERFACE_INDEX_WIFI;
        if (requested_address != 0 && requested_address != 0xFFFFFFFF)
            net.active_guest_interface = requested_interface;
        else if (requested_interface != net.selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE))
            return NET_SYSCALL_RESULT(0);
        const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
        initialize_host_network_context(emuenv, net, emuenv.kernel.mutex, host_address, request->name);
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            net.netAddr = requested_address;
            if (requested_address == 0) {
                net.netMask = 0;
                net.broadcastAddr = 0;
            } else if (net.netMask != 0) {
                net.broadcastAddr = htonl(ntohl(net.netAddr) | ~ntohl(net.netMask));
            }
            net.interface_address_configured = true;
            net.guest_interface_address_configured = requested_address != 0 && requested_address != 0xFFFFFFFF;
            net.refresh_connection_state();
            update_pending_icm_connects(net);
        }
        LOG_INFO_IF(log_enabled, "sceNetSyscallIoctl set interface address sid={} interface={} family={} address={}",
            sid, request->name, request->value.address.sin_family,
            log_hex(static_cast<int>(requested_address)));
        LOG_DEBUG_IF(log_enabled, "NetPS: interface {} primary guest address configured={}", request->name,
            requested_address != 0 && requested_address != 0xFFFFFFFF);
        return NET_SYSCALL_RESULT(0);
    }
    case SCE_NETPS_IOCTL_ADD_IF_ALIAS: {
        if (data_size < sizeof(SceNetPsIfAliasReq))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        const auto *request = static_cast<const SceNetPsIfAliasReq *>(ioctl_data);
        if (!is_virtual_interface(request->name))
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        if (sock->sce_type == SCE_NET_SOCK_ARP) {
            const char *active_interface = process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET ? "eth0" : "wlan0";
            if (std::strncmp(request->name, active_interface, sizeof(request->name)) != 0)
                return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
            const auto arp_socket = std::dynamic_pointer_cast<ArpSocket>(sock);
            if (!arp_socket)
                return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
            net_arp::Ipv4Address sender{}, target{};
            std::memcpy(sender.data(), &request->address.sin_addr.s_addr, sender.size());
            std::memcpy(target.data(), &request->broadcast_address.sin_addr.s_addr, target.size());
            return NET_SYSCALL_RESULT(arp_socket->send_probe(sender, target));
        }
        if (request->address.sin_family != AF_INET)
            return NET_SYSCALL_RESULT(-SCE_NET_EAFNOSUPPORT);
        if (request->netmask.sin_family != 0 && request->netmask.sin_family != AF_INET)
            return NET_SYSCALL_RESULT(-SCE_NET_EAFNOSUPPORT);
        if (std::strncmp(request->name, "lo0", 16) == 0) {
            if (request->address.sin_addr.s_addr != htonl(0x7F000001))
                return NET_SYSCALL_RESULT(-SCE_NET_EADDRNOTAVAIL);
            return NET_SYSCALL_RESULT(0);
        }

        auto &net = *process_network_context->net;
        const bool ethernet_mode = std::strncmp(request->name, "eth0", 16) == 0;
        if (ethernet_mode && !emuenv.cfg.current_config.pstv_mode)
            return NET_SYSCALL_RESULT(-SCE_NET_ENXIO);
        const auto requested_interface = ethernet_mode ? NETPS_INTERFACE_INDEX_ETHERNET : NETPS_INTERFACE_INDEX_WIFI;
        if (request->address.sin_addr.s_addr != 0 && request->address.sin_addr.s_addr != 0xFFFFFFFF)
            net.active_guest_interface = requested_interface;
        else if (requested_interface != net.selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE))
            return NET_SYSCALL_RESULT(0);
        const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
        const char *interface_name = ethernet_mode ? "eth0" : "wlan0";
        initialize_host_network_context(emuenv, net, emuenv.kernel.mutex, host_address, interface_name);
        const uint32_t alias_broadcast_address = request->broadcast_address.sin_family == AF_INET && request->broadcast_address.sin_addr.s_addr != 0
            ? request->broadcast_address.sin_addr.s_addr
            : htonl(ntohl(request->address.sin_addr.s_addr) | ~ntohl(request->netmask.sin_addr.s_addr));
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            net.interface_alias_address = request->address.sin_addr.s_addr;
            net.interface_alias_netmask = request->netmask.sin_addr.s_addr;
            net.interface_alias_broadcast_address = alias_broadcast_address;
            net.interface_alias_configured = true;
            net.refresh_connection_state();
            update_pending_icm_connects(net);
        }
        LOG_DEBUG_IF(log_enabled, "NetPS: interface {} guest alias configured={}", request->name,
            request->address.sin_addr.s_addr != 0 && request->address.sin_addr.s_addr != 0xFFFFFFFF);
        return NET_SYSCALL_RESULT(0);
    }
    case SCE_NETPS_IOCTL_SET_P2P_KEY: {
        if (data_size < sizeof(SceNetSyscallP2pKeyRequest))
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        if (sock->sce_type != SCE_NET_SOCK_DGRAM_P2P && sock->sce_type != SCE_NET_SOCK_STREAM_P2P)
            return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

        const auto *request = static_cast<const SceNetSyscallP2pKeyRequest *>(ioctl_data);
        auto &net = *process_network_context->net;
        std::array<uint8_t, 16> key{};
        std::copy_n(request->key, key.size(), key.begin());
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            net.p2p_key = key;
            net.p2p_key_set = true;

            auto [peer, inserted] = net.p2p_peers.try_emplace({ INADDR_LOOPBACK, SCE_NET_ADHOC_PORT });
            auto &self_peer = peer->second;
            if (!inserted && self_peer.key == key) {
                ++self_peer.references;
            } else {
                self_peer.key = key;
                self_peer.local_port = SCE_NET_ADHOC_PORT;
                self_peer.references = 1;
                self_peer.group = 0;
                self_peer.broadcast = false;
            }
        }
        return NET_SYSCALL_RESULT(0);
    }
    default:
        LOG_WARN("sceNetSyscallIoctl: unsupported socket {}, request={} ({})", sid,
            to_debug_str(emuenv.mem, static_cast<SceNetPsIoctlCommand>(command)), log_hex(command));
        return NET_SYSCALL_RESULT(-SCE_NET_EOPNOTSUPP);
    }
}

EXPORT(int, sceNetSyscallListen, int sid, int backlog) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetListen, sid, backlog));
}

EXPORT(int, sceNetSyscallRecvfrom, Ptr<SceNetSyscallRecvfromParam> param) {
    if (!param)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallRecvfromParam)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallRecvfromParam arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.len && !arguments.buf)
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.buf && !is_valid_addr_len(mem, arguments.buf.address(), arguments.len))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    unsigned int from_capacity = 0;
    if (arguments.fromlen && (!is_valid_addr_len(mem, arguments.fromlen.address(), sizeof(from_capacity)) || !read_guest_memory(mem, arguments.fromlen.address(), &from_capacity, sizeof(from_capacity))))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (!arguments.from) {
        const int received = CALL_EXPORT(sceNetRecvfrom, arguments.sid, arguments.buf, arguments.len,
            arguments.flags, Ptr<SceNetSockaddr>{}, Ptr<unsigned int>{});
        trace_secondary_dns(emuenv, thread, arguments.sid, arguments.buf.address(), arguments.len, received, true, export_name);
        return NET_SYSCALL_RESULT(received);
    }

    const unsigned int capacity = std::min<unsigned int>(from_capacity, sizeof(SceNetSockaddr));
    if (!arguments.fromlen || (capacity && !is_valid_addr_len(mem, arguments.from.address(), capacity)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const int received = CALL_EXPORT(sceNetRecvfrom, arguments.sid, arguments.buf, arguments.len,
        arguments.flags, arguments.from, arguments.fromlen);
    trace_secondary_dns(emuenv, thread, arguments.sid, arguments.buf.address(), arguments.len, received, true, export_name);
    return NET_SYSCALL_RESULT(received);
}

EXPORT(int, sceNetSyscallRecvmsg, int sid, Ptr<SceNetMsghdr> msg, int flags) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    const MemState &mem = thread->cpu->mem;
    if (msg && !is_valid_addr_len(mem, msg.address(), sizeof(SceNetMsghdr)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetRecvmsg, sid, msg, flags));
}

EXPORT(int, sceNetSyscallSendmsg, int sid, Ptr<const SceNetMsghdr> msg, int flags) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    const MemState &mem = thread->cpu->mem;
    if (msg && !is_valid_addr_len(mem, msg.address(), sizeof(SceNetMsghdr)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetSendmsg, sid, msg, flags));
}

EXPORT(int, sceNetSyscallSendto, Ptr<SceNetSyscallSendtoParam> param) {
    if (!param)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallSendtoParam)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallSendtoParam arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.len && !arguments.msg)
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.msg && !is_valid_addr_len(mem, arguments.msg.address(), arguments.len))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.to && !is_valid_addr_len(mem, arguments.to.address(), arguments.tolen))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const int sent = CALL_EXPORT(sceNetSendto, arguments.sid, arguments.msg, arguments.len,
        arguments.flags, arguments.to, arguments.tolen);
    trace_secondary_dns(emuenv, thread, arguments.sid, arguments.msg.address(), arguments.len, sent, false, export_name);
    return NET_SYSCALL_RESULT(sent);
}

EXPORT(int, sceNetSyscallSetsockopt, Ptr<SceNetSyscallSetsockoptParam> param) {
    if (!param) {
        const auto result = NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        LOG_INFO_IF(log_enabled, "sceNetSyscallSetsockopt param=<null> result={}", log_hex(result));
        return result;
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        const auto result = NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
        LOG_INFO_IF(log_enabled, "sceNetSyscallSetsockopt thread unavailable result={}", log_hex(result));
        return result;
    }
    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallSetsockoptParam)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallSetsockoptParam arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.optlen && !arguments.optval)
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    if (arguments.optval && !is_valid_addr_len(mem, arguments.optval.address(), arguments.optlen))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    int optval_word = 0;
    std::string optval_log;
    if (!arguments.optval)
        optval_log = "<null>";
    else if (arguments.optlen < sizeof(optval_word))
        optval_log = "<short>";
    else if (read_guest_memory(mem, arguments.optval.address(), &optval_word, sizeof(optval_word)))
        optval_log = log_hex(optval_word);
    else
        optval_log = "<unreadable>";

    const auto result = NET_SYSCALL_RESULT(CALL_EXPORT(sceNetSetsockopt, arguments.sid, arguments.level, arguments.optname,
        arguments.optval, arguments.optlen));
    LOG_INFO_IF(log_enabled, "sceNetSyscallSetsockopt sid={} level={} optname={} optval[0:4]={} optlen={} result={}",
        arguments.sid, log_hex(static_cast<int>(arguments.level)), log_hex(static_cast<int>(arguments.optname)),
        optval_log, arguments.optlen, log_hex(result));
    return result;
}

EXPORT(int, sceNetSyscallShutdown, int sid, int how) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetShutdown, sid, how));
}

EXPORT(int, sceNetSyscallSocket, Ptr<const char> name, int domain, SceNetSocketType type, SceNetProtocol protocol) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);
    if (name && !is_valid_addr_len(thread->cpu->mem, name.address(), 1))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const auto result = NET_SYSCALL_RESULT(CALL_EXPORT(sceNetSocket, name, domain, type, protocol));
    LOG_INFO_IF(log_enabled, "sceNetSyscallSocket domain={} type={} protocol={} result={}",
        domain, static_cast<int>(type), static_cast<int>(protocol), log_hex(result));
    return result;
}

EXPORT(int, sceNetSyscallSocketAbort, int sid, int flags) {
    return NET_SYSCALL_RESULT(CALL_EXPORT(sceNetSocketAbort, sid, flags));
}

EXPORT(int, sceNetSyscallSysctl, Ptr<SceNetSyscallSysctlParam> param) {
    if (!param)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    MemState &mem = thread->cpu->mem;
    if (!is_valid_addr_len(mem, param.address(), sizeof(SceNetSyscallSysctlParam)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    SceNetSyscallSysctlParam arguments{};
    if (!read_guest_value(mem, param, arguments))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    unsigned int old_length = 0;
    if (arguments.old_length && !read_guest_memory(mem, arguments.old_length.address(), &old_length, sizeof(old_length)))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);
    const unsigned int old_capacity = old_length;

    if (arguments.name_length < 2 || arguments.name_length > 12)
        return NET_SYSCALL_RESULT(-SCE_NET_EINVAL);

    std::array<int, 12> identifiers{};
    const auto name_size = arguments.name_length * sizeof(identifiers[0]);
    if (!arguments.name || !read_guest_memory(mem, arguments.name.address(), identifiers.data(), name_size))
        return NET_SYSCALL_RESULT(-SCE_NET_EFAULT);

    std::string mib;
    for (unsigned int i = 0; i < arguments.name_length; ++i) {
        if (i)
            mib += ',';
        mib += std::to_string(identifiers[i]);
    }

    int result = 0;
    if (identifiers[0] != 4) {
        result = -SCE_NET_EOPNOTSUPP;
    } else if (arguments.name_length == 2 || (identifiers[1] != 0 && arguments.name_length == 3)) {
        result = -SCE_NET_ENOTDIR;
    } else if (identifiers[1] != 0) {
        if (identifiers[1] != 17) {
            result = -SCE_NET_ENOPROTOOPT;
        } else if (arguments.name_length != 6 || identifiers[2] != 0 || identifiers[3] != SCE_NET_AF_INET || identifiers[4] != 1 || arguments.new_data) {
            result = -SCE_NET_EOPNOTSUPP;
        } else {
            const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
            if (!process_network_context) {
                result = process_network_context.error();
            } else {
                const bool ethernet_mode = process_network_context->net->selected_guest_interface(emuenv.cfg.current_config.pstv_mode, emuenv.cfg.ethernet_addr != net_utils::NO_NETWORK_INTERFACE) == NETPS_INTERFACE_INDEX_ETHERNET;
                const auto host_address = get_selected_host_address(emuenv, ethernet_mode);
                const char *interface_name = ethernet_mode ? "eth0" : "wlan0";
                initialize_host_network_context(emuenv, *process_network_context->net, emuenv.kernel.mutex,
                    host_address, interface_name);
                std::vector<uint8_t> route_dump;
                if (!build_route_table_dump(*process_network_context->net, identifiers[3], identifiers[5], route_dump)) {
                    result = -SCE_NET_EOPNOTSUPP;
                } else {
                    old_length = static_cast<unsigned int>(route_dump.size());
                    if (arguments.old_length && !write_guest_memory(mem, arguments.old_length.address(), &old_length, sizeof(old_length))) {
                        result = -SCE_NET_EFAULT;
                    } else if (arguments.old_data && old_capacity < old_length) {
                        result = -SCE_NET_ENOMEM;
                    } else if (arguments.old_data && old_length > 0 && !write_guest_memory(mem, arguments.old_data.address(), route_dump.data(), old_length)) {
                        result = -SCE_NET_EFAULT;
                    }
                }
            }
        }
    } else if (arguments.old_length && !write_guest_memory(mem, arguments.old_length.address(), &old_length, sizeof(old_length))) {
        result = -SCE_NET_EFAULT;
    }

    LOG_INFO_IF(log_enabled, "sceNetSyscallSysctl mib=[{}] old_length={} new_length={} result={}", mib,
        arguments.old_length ? std::to_string(old_length) : "<null>", arguments.new_length, log_hex(result));
    return NET_SYSCALL_RESULT(result);
}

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

#include <../SceAppMgr/SceAppMgr.h>
#include <../SceAppUtil/SceAppUtil.h>
#include <../SceNet/SceNet.h>
#include <../SceNpManager/SceNpManager.h>
#include <appmgr/functions.h>

#include <module/module.h>

#include <dialog/state.h>
#include <io/state.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <net/state.h>
#include <net/types.h>
#include <packages/sfo.h>
#include <rtc/rtc.h>
#include <util/lock_and_find.h>
#include <util/net_utils.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNetCtl);

#define SCE_NETCTL_INFO_SSID_LEN_MAX 32
#define SCE_NETCTL_INFO_CONFIG_NAME_LEN_MAX 64

enum {
    SCE_NET_CTL_ERROR_NOT_INITIALIZED = 0x80412101,
    SCE_NET_CTL_ERROR_NOT_TERMINATED = 0x80412102,
    SCE_NET_CTL_ERROR_CALLBACK_MAX = 0x80412103,
    SCE_NET_CTL_ERROR_ID_NOT_FOUND = 0x80412104,
    SCE_NET_CTL_ERROR_INVALID_ID = 0x80412105,
    SCE_NET_CTL_ERROR_INVALID_CODE = 0x80412106,
    SCE_NET_CTL_ERROR_INVALID_ADDR = 0x80412107,
    SCE_NET_CTL_ERROR_NOT_CONNECTED = 0x80412108,
    SCE_NET_CTL_ERROR_NOT_AVAIL = 0x80412109,
    SCE_NET_CTL_ERROR_AUTO_CONNECT_DISABLED = 0x8041210a,
    SCE_NET_CTL_ERROR_AUTO_CONNECT_FAILED = 0x8041210b,
    SCE_NET_CTL_ERROR_NO_SUITABLE_SETTING_FOR_AUTO_CONNECT = 0x8041210c,
    SCE_NET_CTL_ERROR_DISCONNECTED_FOR_ADHOC_USE = 0x8041210d,
    SCE_NET_CTL_ERROR_DISCONNECT_REQ = 0x8041210e,
    SCE_NET_CTL_ERROR_INVALID_TYPE = 0x8041210f,
    SCE_NET_CTL_ERROR_AUTO_DISCONNECT = 0x80412110,
    SCE_NET_CTL_ERROR_INVALID_SIZE = 0x80412111,
    SCE_NET_CTL_ERROR_FLIGHT_MODE_ENABLED = 0x80412112,
    SCE_NET_CTL_ERROR_WIFI_DISABLED = 0x80412113,
    SCE_NET_CTL_ERROR_WIFI_IN_ADHOC_USE = 0x80412114,
    SCE_NET_CTL_ERROR_ETHERNET_PLUGOUT = 0x80412115,
    SCE_NET_CTL_ERROR_WIFI_DEAUTHED = 0x80412116,
    SCE_NET_CTL_ERROR_WIFI_BEACON_LOST = 0x80412117,
    SCE_NET_CTL_ERROR_DISCONNECTED_FOR_SUSPEND = 0x80412118,
    SCE_NET_CTL_ERROR_COMMUNICATION_ID_NOT_EXIST = 0x80412119,
    SCE_NET_CTL_ERROR_ADHOC_ALREADY_CONNECTED = 0x8041211a,
    SCE_NET_CTL_ERROR_DHCP_TIMEOUT = 0x8041211b,
    SCE_NET_CTL_ERROR_PPPOE_TIMEOUT = 0x8041211c,
    SCE_NET_CTL_ERROR_INSUFFICIENT_MEMORY = 0x8041211d,
    SCE_NET_CTL_ERROR_PSP_ADHOC_JOIN_TIMEOUT = 0x8041211e,
    SCE_NET_CTL_ERROR_UNKNOWN_DEVICE = 0x80412188
};

enum SceNetCtlInfoType {
    SCE_NETCTL_INFO_GET_CNF_NAME = 1,
    SCE_NETCTL_INFO_GET_DEVICE,
    SCE_NETCTL_INFO_GET_ETHER_ADDR,
    SCE_NETCTL_INFO_GET_MTU,
    SCE_NETCTL_INFO_GET_LINK,
    SCE_NETCTL_INFO_GET_BSSID,
    SCE_NETCTL_INFO_GET_SSID,
    SCE_NETCTL_INFO_GET_WIFI_SECURITY,
    SCE_NETCTL_INFO_GET_RSSI_DBM,
    SCE_NETCTL_INFO_GET_RSSI_PERCENTAGE,
    SCE_NETCTL_INFO_GET_CHANNEL,
    SCE_NETCTL_INFO_GET_IP_CONFIG,
    SCE_NETCTL_INFO_GET_DHCP_HOSTNAME,
    SCE_NETCTL_INFO_GET_PPPOE_AUTH_NAME,
    SCE_NETCTL_INFO_GET_IP_ADDRESS,
    SCE_NETCTL_INFO_GET_NETMASK,
    SCE_NETCTL_INFO_GET_DEFAULT_ROUTE,
    SCE_NETCTL_INFO_GET_PRIMARY_DNS,
    SCE_NETCTL_INFO_GET_SECONDARY_DNS,
    SCE_NETCTL_INFO_GET_HTTP_PROXY_CONFIG,
    SCE_NETCTL_INFO_GET_HTTP_PROXY_SERVER,
    SCE_NETCTL_INFO_GET_HTTP_PROXY_PORT,
};

enum SceNetCtlDeviceType {
    SCE_NET_CTL_DEVICE_WIRELESS = 0,
    SCE_NET_CTL_DEVICE_WIRED = 1,
    SCE_NET_CTL_DEVICE_PHONE = 2,
};

typedef union SceNetCtlInfo {
    char cnf_name[SCE_NETCTL_INFO_CONFIG_NAME_LEN_MAX + 1];
    unsigned int device;
    SceNetEtherAddr ether_addr;
    unsigned int mtu;
    unsigned int link;
    SceNetEtherAddr bssid;
    char ssid[SCE_NETCTL_INFO_SSID_LEN_MAX + 1];
    unsigned int wifi_security;
    unsigned int rssi_dbm;
    unsigned int rssi_percentage;
    unsigned int channel;
    unsigned int ip_config;
    char dhcp_hostname[256];
    char pppoe_auth_name[128];
    char ip_address[16];
    char netmask[16];
    char default_route[16];
    char primary_dns[16];
    char secondary_dns[16];
    unsigned int http_proxy_config;
    char http_proxy_server[256];
    unsigned int http_proxy_port;
} SceNetCtlInfo;

enum SceNetCtlNatInfoValues {
    SCE_NET_CTL_NATINFO_STUN_UNCHECKED = 0,
    SCE_NET_CTL_NATINFO_STUN_FAILED = 1,
    SCE_NET_CTL_NATINFO_STUN_OK = 2,
    SCE_NET_CTL_NATINFO_NAT_TYPE_1 = 1,
    SCE_NET_CTL_NATINFO_NAT_TYPE_2 = 2,
    SCE_NET_CTL_NATINFO_NAT_TYPE_3 = 3,
};

struct SceNetCtlNatInfo {
    SceSize size;
    int stun_status;
    int nat_type;
    SceNetInAddr mapped_addr;
};

struct SceNetCtlIfStat {
    SceSize size;
    SceUInt32 totalSec;
    SceUInt64 txBytes;
    SceUInt64 rxBytes;
    SceRtcTick resetTick;
    SceUInt32 reserved[8];
};

#define GET_PROCESS_NETWORK_CONTEXT()                                                                 \
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name); \
    if (!process_network_context)                                                                     \
        return RET_ERROR(process_network_context.error());                                            \
    NetState &process_net = *process_network_context->net;                                            \
    (void)process_net;                                                                                \
    NetCtlState &process_netctl = *process_network_context->netctl

class GuestScratchBuffer {
public:
    GuestScratchBuffer(MemState &mem, uint32_t size, const char *name)
        : mem_(mem)
        , size_(size)
        , address_(alloc(mem, size, name)) {
    }

    ~GuestScratchBuffer() {
        if (address_)
            free(mem_, address_);
    }

    bool write(const void *source) const {
        return address_ && write_guest_memory(mem_, address_, source, size_);
    }

    template <typename T>
    Ptr<T> as() const {
        return Ptr<T>(address_);
    }

    explicit operator bool() const {
        return address_ != 0;
    }

private:
    MemState &mem_;
    uint32_t size_;
    Address address_;
};

static bool is_selected_internet_interface_available(EmuEnvState &emuenv, NetState &net) {
    auto ethernet_index = emuenv.cfg.ethernet_addr;
    auto wifi_index = emuenv.cfg.wifi_addr;
    const bool pstv_mode = emuenv.cfg.current_config.pstv_mode;
    const bool ethernet_mode = net.selected_guest_interface(pstv_mode, ethernet_index != net_utils::NO_NETWORK_INTERFACE)
        == NETPS_INTERFACE_INDEX_ETHERNET;
    const auto host_address = net_utils::select_internet_host_address(net_utils::get_all_assigned_addrs(),
        ethernet_index, wifi_index, ethernet_mode, pstv_mode, emuenv.cfg.dolce_addr);
    if (host_address)
        return true;

    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    net.host_link_up = false;
    net.virtual_wifi_connected = false;
    net.auto_connect_enabled = false;
    net.refresh_connection_state();
    net.set_interface_active(false);
    return false;
}

static bool is_selected_internet_connection_up(EmuEnvState &emuenv, NetState &net) {
    auto ethernet_index = emuenv.cfg.ethernet_addr;
    auto wifi_index = emuenv.cfg.wifi_addr;
    const bool pstv_mode = emuenv.cfg.current_config.pstv_mode;
    const bool ethernet_mode = net.selected_guest_interface(pstv_mode, ethernet_index != net_utils::NO_NETWORK_INTERFACE)
        == NETPS_INTERFACE_INDEX_ETHERNET;
    if (!is_selected_internet_interface_available(emuenv, net))
        return false;
    if (pstv_mode && ethernet_mode)
        return true;

    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    return net.virtual_wifi_connected;
}

static void adhoc_thread(EmuEnvState &emuenv, int thread_id) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, "SceNetCtl adhoc thread");
    if (!process_network_context)
        return;
    NetState &process_net = *process_network_context->net;
    NetCtlState &process_netctl = *process_network_context->netctl;
    MemState &mem = process_network_context->thread->cpu->mem;

    LOG_INFO("Adhoc thread started");
    constexpr uint16_t AUTH_RECV_VPORT = 0x8235;
    constexpr uint16_t AUTH_SEND_VPORT = 0x8236;

    const auto handle_error_and_disconnect = [&](int recv_id, int send_id = 0) {
        // Close the sockets if they are valid
        if (recv_id > 0)
            close_net_socket(emuenv, thread_id, recv_id);
        if (send_id > 0)
            close_net_socket(emuenv, thread_id, send_id);

        {
            // Set the adhoc state and event to disconnected and notify the condition variable
            std::lock_guard<std::mutex> lock(process_netctl.mutex);
            process_netctl.adhocState = SCE_NET_CTL_STATE_DISCONNECTED;
            process_netctl.adhocEvent = SCE_NET_CTL_EVENT_TYPE_DISCONNECTED;
            process_netctl.adhocCondVarReady = false;
            process_netctl.adhocCondVar.notify_all();
        }

        {
            // Set the common dialog status to finished with user canceled result
            std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
            if (emuenv.common_dialog.type == NETCHECK_DIALOG && emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING) {
                emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
                emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_USER_CANCELED;
            }
        }

        LOG_ERROR("Adhoc thread: error occurred, closing sockets");
    };

    while (process_netctl.adhocThreadRun.load()) {
        {
            std::unique_lock<std::mutex> lock(process_netctl.mutex);
            process_netctl.adhocCondVar.wait(lock, [&process_netctl] {
                return process_netctl.adhocCondVarReady || !process_netctl.adhocThreadRun;
            });
            if (!process_netctl.adhocThreadRun)
                break;
        }

        LOG_INFO("Adhoc thread: starting network loop");

        const SceNetSockaddrIn recvBind{
            .sin_len = sizeof(SceNetSockaddrIn),
            .sin_family = AF_INET,
            .sin_port = htons(SCE_NET_ADHOC_PORT),
            .sin_addr{ .s_addr = htonl(INADDR_ANY) },
            .sin_vport = htons(AUTH_RECV_VPORT),
        };

        constexpr char recv_name[] = "SceNetAdhocAuthRecv";
        GuestScratchBuffer recv_name_guest(mem, sizeof(recv_name), "SceNetCtl adhoc recv name");
        if (!recv_name_guest || !recv_name_guest.write(recv_name)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc recv socket name");
            handle_error_and_disconnect(0);
            continue;
        }
        const auto recv_id = CALL_EXPORT(sceNetSocket, recv_name_guest.as<const char>(), SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM_P2P, SCE_NET_IPPROTO_IP);
        if (recv_id < 0) {
            LOG_ERROR("Failed to create adhoc recv socket: {}", log_hex(recv_id));
            handle_error_and_disconnect(recv_id);
            continue;
        }

        constexpr uint32_t timeout = 100000;
        GuestScratchBuffer timeout_guest(mem, sizeof(timeout), "SceNetCtl adhoc recv timeout");
        if (!timeout_guest || !timeout_guest.write(&timeout)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc receive timeout");
            handle_error_and_disconnect(recv_id);
            continue;
        }
        int32_t res;
        if ((res = CALL_EXPORT(sceNetSetsockopt, recv_id, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO,
                 timeout_guest.as<const void>(), sizeof(timeout)))
            < 0) {
            LOG_ERROR("Failed to set recv timeout on adhoc socket: {}", log_hex(res));
            handle_error_and_disconnect(recv_id);
            continue;
        }

        GuestScratchBuffer recv_bind_guest(mem, sizeof(recvBind), "SceNetCtl adhoc recv address");
        if (!recv_bind_guest || !recv_bind_guest.write(&recvBind)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc receive address");
            handle_error_and_disconnect(recv_id);
            continue;
        }
        if ((res = CALL_EXPORT(sceNetBind, recv_id, recv_bind_guest.as<const SceNetSockaddr>(), sizeof(recvBind))) < 0) {
            LOG_ERROR("Failed to bind adhoc recv socket: {}", log_hex(res));
            handle_error_and_disconnect(recv_id);
            continue;
        }

        constexpr char send_name[] = "SceNetAdhocAuthSend";
        GuestScratchBuffer send_name_guest(mem, sizeof(send_name), "SceNetCtl adhoc send name");
        if (!send_name_guest || !send_name_guest.write(send_name)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc send socket name");
            handle_error_and_disconnect(recv_id);
            continue;
        }
        const auto send_id = CALL_EXPORT(sceNetSocket, send_name_guest.as<const char>(), SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM_P2P, SceNetProtocol(0));
        if (send_id < 0) {
            LOG_ERROR("Failed to create adhoc send socket: {}", log_hex(send_id));
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }

        const auto val = 1;
        GuestScratchBuffer broadcast_guest(mem, sizeof(val), "SceNetCtl adhoc broadcast option");
        if (!broadcast_guest || !broadcast_guest.write(&val)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc broadcast option");
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }
        if ((res = CALL_EXPORT(sceNetSetsockopt, send_id, SCE_NET_SOL_SOCKET, SCE_NET_SO_BROADCAST,
                 broadcast_guest.as<const void>(), sizeof(val)))
            < 0) {
            LOG_ERROR("Failed to set broadcast option on adhoc send socket: {}", log_hex(res));
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }

        SceNetSockaddrIn sendBind{
            .sin_len = sizeof(SceNetSockaddrIn),
            .sin_family = SCE_NET_AF_INET,
            .sin_port = htons(SCE_NET_ADHOC_PORT),
            .sin_addr{ .s_addr = htonl(INADDR_ANY) },
            .sin_vport = htons(AUTH_SEND_VPORT),
        };

        GuestScratchBuffer send_bind_guest(mem, sizeof(sendBind), "SceNetCtl adhoc send address");
        if (!send_bind_guest || !send_bind_guest.write(&sendBind)) {
            LOG_ERROR("Failed to allocate guest memory for adhoc send address");
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }
        if ((res = CALL_EXPORT(sceNetBind, send_id, send_bind_guest.as<const SceNetSockaddr>(), sizeof(sendBind))) < 0) {
            LOG_ERROR("Failed to bind adhoc send socket: {}", log_hex(res));
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }

        const auto snd_sock = lock_and_find(send_id, process_net.socks, process_netctl.mutex);
        if (!snd_sock) {
            LOG_ERROR("Failed to find send socket with ID {} in the list", send_id);
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }

        const auto rcv_sock = lock_and_find(recv_id, process_net.socks, process_netctl.mutex);
        if (!rcv_sock) {
            LOG_ERROR("Failed to find recv socket with ID {} in the list", recv_id);
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }

        if (emuenv.cfg.adhoc_addr != process_net.current_addr_index) {
            // If address has changed, reinitialize the network address and broadcast address
            std::lock_guard<std::mutex> lock(process_netctl.mutex);
            net_utils::init_address(emuenv.cfg.adhoc_addr, process_net.netAddr, process_net.broadcastAddr, process_net.netMask);
            process_net.interface_address_configured = false;
            process_net.current_addr_index = emuenv.cfg.adhoc_addr;
        }

        const SceNetSockaddrIn to{
            .sin_len = sizeof(SceNetSockaddrIn),
            .sin_family = AF_INET,
            .sin_port = htons(SCE_NET_ADHOC_PORT),
            .sin_addr{ .s_addr = process_net.broadcastAddr },
            .sin_vport = htons(AUTH_RECV_VPORT),
        };

        // Retrieve the app version from the SFO file
        std::string app_ver_string;
        int32_t app_ver = 0x00010000; // Default version 1.00
        if (sfo::get_data_by_key(app_ver_string, emuenv.sfo_handle, "APP_VER")) {
            // Parse version string like "1.05" to uint32_t as 0x00010005
            unsigned major = 0, minor = 0;
            if (sscanf(app_ver_string.c_str(), "%u.%u", &major, &minor) == 2)
                app_ver = (major << 16) | minor;
        }

        SceNetCtlAdhocPeerInfo selfInfo{
            .addr = { .s_addr = process_net.netAddr },
            .lastRecv = 0,
            .appVer = app_ver,
            .isValidNpId = 1,
        };

        std::vector<int8_t> username(SCE_SYSTEM_PARAM_USERNAME_MAXSIZE);
        apputil_copy_system_username(emuenv.io.user_name, reinterpret_cast<SceChar8 *>(username.data()), sizeof(selfInfo.username));
        if (sce_np_manager_populate_np_id(emuenv.io.user_name, selfInfo.npId) != 0)
            selfInfo.isValidNpId = 0;
        std::strncpy(selfInfo.username, reinterpret_cast<const char *>(username.data()), sizeof(selfInfo.username) - 1);
        selfInfo.username[sizeof(selfInfo.username) - 1] = '\0';

        {
            // Notify the common dialog that the adhoc connection is established
            std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
            if (emuenv.common_dialog.type == NETCHECK_DIALOG && emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING) {
                emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
                emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
            }
        }

        {
            // Set the adhoc event and state to indicate that the connection is established
            std::lock_guard<std::mutex> lock(process_netctl.mutex);
            process_netctl.adhocState = SCE_NET_CTL_STATE_IPOBTAINED;
            process_netctl.adhocEvent = SCE_NET_CTL_EVENT_TYPE_IPOBTAINED;
        }

        // Timeout for peer inactivity set to 5 seconds, expressed in microseconds
        constexpr uint64_t TIMEOUT_USEC = 5'000'000;

        // Interval for sending our peer info to the network set to 1 second, expressed in microseconds
        constexpr uint64_t SEND_INTERVAL_USEC = 1'000'000;

        const auto get_current_ticks = [&] {
            return emuenv.kernel.process_elapsed_time_at(mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
        };
        const auto initial_ticks = get_current_ticks();
        if (!initial_ticks) {
            handle_error_and_disconnect(recv_id, send_id);
            continue;
        }
        uint64_t lastSendTicks = *initial_ticks - SEND_INTERVAL_USEC;
        while (process_netctl.adhocCondVarReady.load()) {
            const auto current_ticks = get_current_ticks();
            if (!current_ticks) {
                handle_error_and_disconnect(recv_id, send_id);
                break;
            }
            const uint64_t currentTicks = *current_ticks;
            std::erase_if(process_netctl.adhocPeers, [&](const SceNetCtlAdhocPeerInfo &peer) {
                return currentTicks - peer.lastRecv > TIMEOUT_USEC;
            });

            // Send the self info to other peers every 1 second
            if ((currentTicks - lastSendTicks) >= SEND_INTERVAL_USEC) {
                snd_sock->send_packet(&selfInfo, sizeof(selfInfo), 0, (SceNetSockaddr *)&to, sizeof(to));
                lastSendTicks = currentTicks;
            }

            // Wait for incoming packets
            SceNetSockaddrIn fromAddr{};
            auto fromlen = uint32_t(sizeof(fromAddr));
            SceNetCtlAdhocPeerInfo peerInfo{};
            const auto res = rcv_sock->recv_packet(&peerInfo, sizeof(SceNetCtlAdhocPeerInfo), 0, (SceNetSockaddr *)&fromAddr, &fromlen);
            if ((res > 0) && (res == sizeof(SceNetCtlAdhocPeerInfo)) && (fromAddr.sin_addr.s_addr != process_net.netAddr)) {
                auto peerIt = std::find_if(
                    process_netctl.adhocPeers.begin(),
                    process_netctl.adhocPeers.end(),
                    [&](const SceNetCtlAdhocPeerInfo &peer) {
                        return peer.addr.s_addr == fromAddr.sin_addr.s_addr;
                    });

                if (peerIt != process_netctl.adhocPeers.end()) {
                    // If the peer is already in the list, update its lastRecv time
                    peerIt->lastRecv = currentTicks;
                } else {
                    // Add the peer info to the list if the packet is a valid peer info packet
                    peerInfo.lastRecv = currentTicks;
                    process_netctl.adhocPeers.push_back(peerInfo);
                }
            }
        }

        // Close the sockets when the loop ends
        close_net_socket(emuenv, thread_id, recv_id);
        close_net_socket(emuenv, thread_id, send_id);

        {
            // Notify the event and update the adhoc state
            std::lock_guard<std::mutex> lock(process_netctl.mutex);
            process_netctl.adhocState = SCE_NET_CTL_STATE_DISCONNECTED;
            process_netctl.adhocEvent = SCE_NET_CTL_EVENT_TYPE_DISCONNECT_REQ_FINISHED;
        }

        LOG_INFO("Adhoc thread: stopping network loop");
    }

    LOG_INFO("Adhoc thread stopped");
}

EXPORT(int, sceNetCtlAdhocDisconnect) {
    TRACY_FUNC(sceNetCtlAdhocDisconnect);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited)
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);
    process_netctl.adhocPeers.clear();
    process_netctl.adhocCondVarReady = false;
    process_netctl.adhocCondVar.notify_all();

    return STUBBED("Stub");
}

EXPORT(int, sceNetCtlAdhocGetInAddr, SceNetInAddr *inaddr) {
    TRACY_FUNC(sceNetCtlAdhocGetInAddr, inaddr);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!inaddr)
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);

    inaddr->s_addr = process_net.netAddr;

    return 0;
}

EXPORT(int, sceNetCtlAdhocGetPeerList, SceSize *peerInfoNum, SceNetCtlAdhocPeerInfo *peerInfo) {
    TRACY_FUNC(sceNetCtlAdhocGetPeerList, peerInfoNum, peerInfo);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited)
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);

    if (!peerInfoNum)
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);

    std::lock_guard<std::mutex> lock(process_netctl.mutex);
    if (peerInfo)
        memcpy(peerInfo, process_netctl.adhocPeers.data(), process_netctl.adhocPeers.size() * sizeof(*peerInfo));

    *peerInfoNum = process_netctl.adhocPeers.size();

    return 0;
}

EXPORT(int, sceNetCtlAdhocGetResult, int eventType, int *errorCode) {
    TRACY_FUNC(sceNetCtlAdhocGetResult, eventType, errorCode);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!errorCode) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    *errorCode = 0;
    return 0;
}

EXPORT(int, sceNetCtlAdhocGetState, int *state) {
    TRACY_FUNC(sceNetCtlAdhocGetState, state);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited)
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);

    if (!state)
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);

    *state = process_netctl.adhocState;
    return 0;
}

EXPORT(int, sceNetCtlAdhocRegisterCallback, Ptr<void> func, Ptr<void> arg, int *cid) {
    TRACY_FUNC(sceNetCtlAdhocRegisterCallback, func, arg, cid);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!func || !cid) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);

    // Find the next available slot
    int next_id = 0;
    for (const auto &callback : process_netctl.adhocCallbacks) {
        if (callback.pc == 0) {
            break;
        }
        next_id++;
    }

    if (next_id == 8) {
        return RET_ERROR(SCE_NET_CTL_ERROR_CALLBACK_MAX);
    }

    process_netctl.adhocCallbacks[next_id].pc = func.address();
    process_netctl.adhocCallbacks[next_id].arg = arg.address();
    *cid = next_id;
    return 0;
}

EXPORT(int, sceNetCtlAdhocUnregisterCallback, int cid) {
    TRACY_FUNC(sceNetCtlAdhocUnregisterCallback, cid);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if ((cid < 0) || (cid >= 8)) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ID);
    }

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);
    process_netctl.adhocCallbacks[cid].pc = 0;
    process_netctl.adhocCallbacks[cid].arg = 0;
    return 0;
}

EXPORT(int, sceNetCtlCheckCallback) {
    TRACY_FUNC(sceNetCtlCheckCallback);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    const bool connected = is_selected_internet_interface_available(emuenv, process_net);
    if (connected != (process_net.state == 1)) {
        const auto event = connected ? SCE_NET_CTL_EVENT_TYPE_IPOBTAINED : SCE_NET_CTL_EVENT_TYPE_DISCONNECTED;
        for (auto &callback : process_netctl.callbacks) {
            if (callback.pc != 0)
                thread->call_guest(callback.pc, { event, callback.arg });
        }
        process_net.state = connected ? 1 : 0;
    }

    // Check if there are any adhoc events to notify
    if ((process_netctl.adhocEvent != SCE_NET_CTL_EVENT_TYPE_NONE) && (process_netctl.adhocEvent != process_netctl.lastNotifiedAdhocEvent)) {
        for (auto &callback : process_netctl.adhocCallbacks) {
            if (callback.pc != 0)
                thread->call_guest(callback.pc, { process_netctl.adhocEvent, callback.arg });
        }

        // Update the last notified adhoc event
        process_netctl.lastNotifiedAdhocEvent = process_netctl.adhocEvent;
    }

    return STUBBED("Stub");
}

EXPORT(int, sceNetCtlGetIfStat, int device, SceNetCtlIfStat *ifstat) {
    TRACY_FUNC(sceNetCtlGetIfStat, device, ifstat);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!ifstat) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    if (ifstat->size != sizeof(SceNetCtlIfStat)) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_SIZE);
    }

    return UNIMPLEMENTED();
}

EXPORT(int, sceNetCtlGetNatInfo, SceNetCtlNatInfo *natinfo) {
    TRACY_FUNC(sceNetCtlGetNatInfo, natinfo);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!natinfo) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    // Temporary workaround: no STUN check is done, so this result is assumed, not measured. A finished
    // check with NAT type 2 (the common case behind a home router) is reported because games wait for
    // the check before going online (LittleBigPlanet PS Vita waits 30 seconds when no result arrives).
    // mapped_addr stays empty since no mapping was discovered; P2P code must not rely on it. A real
    // check could use the address an RPCN server sees for the emulator's UDP traffic.
    STUBBED("No STUN check, reports NAT type 2");
    natinfo->stun_status = SCE_NET_CTL_NATINFO_STUN_OK;
    natinfo->nat_type = SCE_NET_CTL_NATINFO_NAT_TYPE_2;
    natinfo->mapped_addr = {};
    return 0;
}

EXPORT(int, sceNetCtlGetPhoneMaxDownloadableSize, SceInt64 *maxDownloadableSize) {
    TRACY_FUNC(sceNetCtlGetPhoneMaxDownloadableSize, maxDownloadableSize);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!maxDownloadableSize) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    *maxDownloadableSize = 0x7fffffffffffffffLL; // Unlimited
    return STUBBED("maxDownloadableSize = Unlimited");
}

EXPORT(int, sceNetCtlInetGetInfo, int code, SceNetCtlInfo *info) {
    TRACY_FUNC(sceNetCtlInetGetInfo, code, info);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!info) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    const auto addr = net_utils::get_selected_assigned_addr(emuenv.cfg.adhoc_addr);

    switch (code) {
    case SCE_NETCTL_INFO_GET_DEVICE:
        info->device = 0; /*SCE_NET_CTL_DEVICE_WIRELESS*/
        // STUBBED("SCE_NETCTL_INFO_GET_DEVICE return SCE_NET_CTL_DEVICE_WIRELESS");
        break;
    case SCE_NETCTL_INFO_GET_ETHER_ADDR: {
        SceNetEtherAddr ether_addr{};
        MemState &mem = process_network_context->thread->cpu->mem;
        GuestScratchBuffer ether_addr_guest(mem, sizeof(ether_addr), "SceNetCtl ethernet address");
        if (!ether_addr_guest || !ether_addr_guest.write(&ether_addr))
            return RET_ERROR(SCE_NET_CTL_ERROR_NOT_AVAIL);
        const int result = CALL_EXPORT(sceNetGetMacAddress, ether_addr_guest.as<SceNetEtherAddr>(), 0);
        if (result >= 0 && !read_guest_memory(mem, ether_addr_guest.as<SceNetEtherAddr>().address(), &ether_addr, sizeof(ether_addr)))
            return RET_ERROR(SCE_NET_CTL_ERROR_NOT_AVAIL);
        static constexpr unsigned char zero_mac[sizeof(ether_addr.data)]{};
        const bool valid = result >= 0 && std::memcmp(ether_addr.data, zero_mac, sizeof(zero_mac)) != 0;
        if (!valid)
            return RET_ERROR(SCE_NET_CTL_ERROR_NOT_AVAIL);

        info->ether_addr = ether_addr;
        break;
    }
    case SCE_NETCTL_INFO_GET_RSSI_PERCENTAGE:
        info->rssi_percentage = 100;
        // STUBBED("code SCE_NETCTL_INFO_GET_RSSI_PERCENTAGE return 100%");
        break;
    case SCE_NETCTL_INFO_GET_IP_ADDRESS:
        std::strncpy(info->ip_address, addr.addr.c_str(), sizeof(info->ip_address) - 1);
        info->ip_address[sizeof(info->ip_address) - 1] = '\0';
        break;
    case SCE_NETCTL_INFO_GET_NETMASK:
        std::strncpy(info->netmask, addr.netMask.c_str(), sizeof(info->netmask) - 1);
        info->netmask[sizeof(info->netmask) - 1] = '\0';
        break;
    default:
        switch (code) {
        case SCE_NETCTL_INFO_GET_CNF_NAME:
            STUBBED("code SCE_NETCTL_INFO_GET_CNF_NAME not implemented");
            break;
        case SCE_NETCTL_INFO_GET_MTU:
            STUBBED("code SCE_NETCTL_INFO_GET_MTU not implemented");
            break;
        case SCE_NETCTL_INFO_GET_LINK:
            STUBBED("code SCE_NETCTL_INFO_GET_LINK not implemented");
            break;
        case SCE_NETCTL_INFO_GET_BSSID:
            STUBBED("code SCE_NETCTL_INFO_GET_BSSID not implemented");
            break;
        case SCE_NETCTL_INFO_GET_SSID:
            STUBBED("code SCE_NETCTL_INFO_GET_SSID not implemented");
            break;
        case SCE_NETCTL_INFO_GET_WIFI_SECURITY:
            STUBBED("code SCE_NETCTL_INFO_GET_WIFI_SECURITY not implemented");
            break;
        case SCE_NETCTL_INFO_GET_RSSI_DBM:
            STUBBED("code SCE_NETCTL_INFO_GET_RSSI_DBM not implemented");
            break;
        case SCE_NETCTL_INFO_GET_CHANNEL:
            STUBBED("code SCE_NETCTL_INFO_GET_CHANNEL not implemented");
            break;
        case SCE_NETCTL_INFO_GET_IP_CONFIG:
            STUBBED("code SCE_NETCTL_INFO_GET_IP_CONFIG not implemented");
            break;
        case SCE_NETCTL_INFO_GET_DHCP_HOSTNAME:
            STUBBED("code SCE_NETCTL_INFO_GET_DHCP_HOSTNAME not implemented");
            break;
        case SCE_NETCTL_INFO_GET_PPPOE_AUTH_NAME:
            STUBBED("code SCE_NETCTL_INFO_GET_PPPOE_AUTH_NAME not implemented");
            break;
        case SCE_NETCTL_INFO_GET_DEFAULT_ROUTE:
            STUBBED("code SCE_NETCTL_INFO_GET_DEFAULT_ROUTE not implemented");
            break;
        case SCE_NETCTL_INFO_GET_PRIMARY_DNS:
            STUBBED("code SCE_NETCTL_INFO_GET_PRIMARY_DNS not implemented");
            break;
        case SCE_NETCTL_INFO_GET_SECONDARY_DNS:
            STUBBED("code SCE_NETCTL_INFO_GET_SECONDARY_DNS not implemented");
            break;
        case SCE_NETCTL_INFO_GET_HTTP_PROXY_CONFIG:
            STUBBED("code SCE_NETCTL_INFO_GET_HTTP_PROXY_CONFIG not implemented");
            break;
        case SCE_NETCTL_INFO_GET_HTTP_PROXY_SERVER:
            STUBBED("code SCE_NETCTL_INFO_GET_HTTP_PROXY_SERVER not implemented");
            break;
        case SCE_NETCTL_INFO_GET_HTTP_PROXY_PORT:
            STUBBED("code SCE_NETCTL_INFO_GET_HTTP_PROXY_PORT not implemented");
            break;
        default:
            LOG_ERROR("Unknown code:{}", log_hex(code));
        }
    }
    return 0;
}

EXPORT(int, sceNetCtlInetGetResult, int eventType, int *errorCode) {
    TRACY_FUNC(sceNetCtlInetGetResult, eventType, errorCode);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!errorCode) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    *errorCode = 0;
    return 0;
}

EXPORT(int, sceNetCtlInetGetState, Ptr<int> state) {
    TRACY_FUNC(sceNetCtlInetGetState, state);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!state) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    const int connection_state = is_selected_internet_connection_up(emuenv, process_net)
        ? SCE_NET_CTL_STATE_IPOBTAINED
        : SCE_NET_CTL_STATE_DISCONNECTED;
    if (!write_guest_memory(process_network_context->thread->cpu->mem, state.address(), &connection_state, sizeof(connection_state)))
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    return 0;
}

EXPORT(int, sceNetCtlInetRegisterCallback, Ptr<void> func, Ptr<void> arg, int *cid) {
    TRACY_FUNC(sceNetCtlInetRegisterCallback, func, arg, cid);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if (!func || !cid) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ADDR);
    }

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);

    // Find the next available slot
    int next_id = 0;
    for (const auto &callback : process_netctl.callbacks) {
        if (callback.pc == 0) {
            break;
        }
        next_id++;
    }

    if (next_id == 8) {
        return RET_ERROR(SCE_NET_CTL_ERROR_CALLBACK_MAX);
    }

    process_netctl.callbacks[next_id].pc = func.address();
    process_netctl.callbacks[next_id].arg = arg.address();
    *cid = next_id;
    return 0;
}

EXPORT(int, sceNetCtlInetUnregisterCallback, int cid) {
    TRACY_FUNC(sceNetCtlInetUnregisterCallback, cid);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);
    }

    if ((cid < 0) || (cid >= 8)) {
        return RET_ERROR(SCE_NET_CTL_ERROR_INVALID_ID);
    }

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);
    process_netctl.callbacks[cid].pc = 0;
    process_netctl.callbacks[cid].arg = 0;

    return 0;
}

EXPORT(int, sceNetCtlInit) {
    TRACY_FUNC(sceNetCtlInit);
    GET_PROCESS_NETWORK_CONTEXT();

    if (process_netctl.inited) {
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_TERMINATED);
    }

    const std::lock_guard<std::mutex> lock(process_netctl.mutex);
    process_netctl.adhocCallbacks.fill({ 0, 0 });
    process_netctl.callbacks.fill({ 0, 0 });

    process_netctl.inited = true;
    process_netctl.adhocThreadRun = true;
    process_netctl.adhocThread = std::thread(adhoc_thread, std::ref(emuenv), thread_id);

    return STUBBED("Stub");
}

EXPORT(int, SceNetCtl_719DD1DA) {
    TRACY_FUNC(SceNetCtl_719DD1DA);
    GET_PROCESS_NETWORK_CONTEXT();

    if (!process_netctl.inited)
        return RET_ERROR(SCE_NET_CTL_ERROR_NOT_INITIALIZED);

    return STUBBED("NetCtl service query");
}

EXPORT(void, sceNetCtlTerm) {
    TRACY_FUNC(sceNetCtlTerm);
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context) {
        LOG_ERROR("Failed to terminate SceNetCtl: {}", process_network_context.error());
        return;
    }
    NetCtlState &process_netctl = *process_network_context->netctl;
    STUBBED("Stub");
    process_netctl.inited = false;

    {
        const std::lock_guard<std::mutex> lock(process_netctl.mutex);
        process_netctl.adhocThreadRun = false;
        process_netctl.adhocCondVarReady = false;
        process_netctl.adhocCondVar.notify_all();
    }

    if (process_netctl.adhocThread.joinable()) {
        ThreadHostWait host_wait(emuenv.kernel.get_thread(thread_id));
        process_netctl.adhocThread.join();
    }

    process_netctl.adhocState = SCE_NET_CTL_STATE_DISCONNECTED;
    process_netctl.adhocEvent = SCE_NET_CTL_EVENT_TYPE_NONE;
    process_netctl.lastNotifiedAdhocEvent = SCE_NET_CTL_EVENT_TYPE_NONE;
    process_netctl.adhocPeers.clear();
}

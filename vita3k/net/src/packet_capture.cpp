// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <net/packet_capture.h>
#include <net/socket.h>
#include <util/log.h>
#include <util/net_utils.h>

#include <cstddef>
#include <limits>
#include <string>
#include <utility>

#ifdef _WIN32
#include <windows.h>

namespace {
struct PcapHandle;

struct PcapPacketHeader {
    timeval timestamp;
    uint32_t captured_length;
    uint32_t packet_length;
};

struct PcapFilter {
    uint32_t instruction_count;
    void *instructions;
};

static_assert(sizeof(timeval) == 8);
static_assert(offsetof(PcapPacketHeader, captured_length) == 8);
static_assert(sizeof(PcapPacketHeader) == 16);
static_assert(offsetof(PcapFilter, instructions) == (sizeof(void *) == 8 ? 8 : 4));

constexpr size_t pcap_error_buffer_size = 256;
constexpr int pcap_ethernet_link_type = 1;
constexpr uint32_t pcap_unknown_netmask = 0xFFFFFFFFu;

struct NpcapApi {
    HMODULE module = nullptr;
    PcapHandle *(__cdecl *open_live)(const char *, int, int, int, char *) = nullptr;
    void(__cdecl *close)(PcapHandle *) = nullptr;
    int(__cdecl *datalink)(PcapHandle *) = nullptr;
    int(__cdecl *setnonblock)(PcapHandle *, int, char *) = nullptr;
    int(__cdecl *compile)(PcapHandle *, PcapFilter *, const char *, int, uint32_t) = nullptr;
    int(__cdecl *setfilter)(PcapHandle *, PcapFilter *) = nullptr;
    void(__cdecl *freecode)(PcapFilter *) = nullptr;
    int(__cdecl *next_ex)(PcapHandle *, PcapPacketHeader **, const uint8_t **) = nullptr;
    int(__cdecl *sendpacket)(PcapHandle *, const uint8_t *, int) = nullptr;
    char *(__cdecl *geterr)(PcapHandle *) = nullptr;

    NpcapApi() {
        wchar_t system_dir[MAX_PATH]{};
        const auto length = GetSystemDirectoryW(system_dir, MAX_PATH);
        if (!length || length >= MAX_PATH)
            return;
        const std::wstring path = std::wstring(system_dir) + L"\\Npcap\\wpcap.dll";
        module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            return;
#define LOAD_NPCAP(member, name) member = reinterpret_cast<decltype(member)>(GetProcAddress(module, #name))
        LOAD_NPCAP(open_live, pcap_open_live);
        LOAD_NPCAP(close, pcap_close);
        LOAD_NPCAP(datalink, pcap_datalink);
        LOAD_NPCAP(setnonblock, pcap_setnonblock);
        LOAD_NPCAP(compile, pcap_compile);
        LOAD_NPCAP(setfilter, pcap_setfilter);
        LOAD_NPCAP(freecode, pcap_freecode);
        LOAD_NPCAP(next_ex, pcap_next_ex);
        LOAD_NPCAP(sendpacket, pcap_sendpacket);
        LOAD_NPCAP(geterr, pcap_geterr);
#undef LOAD_NPCAP
    }
    ~NpcapApi() {
        if (module)
            FreeLibrary(module);
    }
    bool available() const {
        return module && open_live && close && datalink && setnonblock && compile && setfilter && freecode && next_ex && sendpacket && geterr;
    }
};

NpcapApi &npcap() {
    static NpcapApi api;
    return api;
}
} // namespace
#endif

struct PacketCapture::Impl {
#ifdef _WIN32
    PcapHandle *capture = nullptr;
    ~Impl() {
        if (capture)
            npcap().close(capture);
    }
#endif
};

PacketCapture::PacketCapture(std::unique_ptr<Impl> state)
    : impl(std::move(state)) {}

PacketCapture::~PacketCapture() = default;

std::unique_ptr<PacketCapture> PacketCapture::open(const net_utils::AssignedAddr &adapter, const char *filter, int &error) {
#ifdef _WIN32
    if (!npcap().available()) {
        LOG_ERROR("NetPS capture: Npcap is unavailable or missing required functions");
        error = SCE_NET_ERROR_EOPNOTSUPP;
        return {};
    }
    if (adapter.adapter_id.empty() || !adapter.has_hardware_address || !adapter.link_up) {
        LOG_ERROR("NetPS capture: selected adapter is not usable for Ethernet capture");
        error = SCE_NET_ERROR_ENETDOWN;
        return {};
    }
    if (!filter || !*filter) {
        LOG_ERROR("NetPS capture: missing capture filter");
        error = SCE_NET_ERROR_EINVAL;
        return {};
    }
    const std::string device = "\\Device\\NPF_" + adapter.adapter_id;
    char errbuf[pcap_error_buffer_size]{};
    auto *capture = npcap().open_live(device.c_str(), 65535, 0, 50, errbuf);
    if (!capture) {
        LOG_ERROR("NetPS capture: failed to open selected adapter: {}", errbuf);
        error = SCE_NET_ERROR_EACCES;
        return {};
    }
    auto close_capture = npcap().close;
    std::unique_ptr<PcapHandle, decltype(close_capture)> capture_guard(capture, close_capture);
    if (npcap().datalink(capture) != pcap_ethernet_link_type || npcap().setnonblock(capture, 1, errbuf) < 0) {
        LOG_ERROR("NetPS capture: unsupported adapter link type or nonblocking capture: {}", errbuf);
        error = SCE_NET_ERROR_EOPNOTSUPP;
        return {};
    }
    PcapFilter program{};
    if (npcap().compile(capture, &program, filter, 1, pcap_unknown_netmask) < 0) {
        LOG_ERROR("NetPS capture: failed to compile capture filter: {}", npcap().geterr(capture));
        error = SCE_NET_ERROR_EIO;
        return {};
    }
    const int filter_result = npcap().setfilter(capture, &program);
    npcap().freecode(&program);
    if (filter_result < 0) {
        LOG_ERROR("NetPS capture: failed to install capture filter: {}", npcap().geterr(capture));
        error = SCE_NET_ERROR_EIO;
        return {};
    }
    auto state = std::make_unique<Impl>();
    state->capture = capture_guard.release();
    error = 0;
    return std::unique_ptr<PacketCapture>(new PacketCapture(std::move(state)));
#else
    (void)adapter;
    (void)filter;
    LOG_WARN_ONCE("NetPS capture: Npcap backend is only available on Windows");
    error = SCE_NET_ERROR_EOPNOTSUPP;
    return {};
#endif
}

int PacketCapture::read(std::span<const uint8_t> &frame) {
    frame = {};
#ifdef _WIN32
    PcapPacketHeader *header = nullptr;
    const uint8_t *data = nullptr;
    const int result = npcap().next_ex(impl->capture, &header, &data);
    if (result < 0) {
        LOG_ERROR("NetPS capture: receive failed: {}", npcap().geterr(impl->capture));
        return SCE_NET_ERROR_EIO;
    }
    if (result == 0)
        return 0;
    if (!header || !data || header->captured_length > header->packet_length) {
        LOG_ERROR("NetPS capture: invalid packet metadata");
        return SCE_NET_ERROR_EIO;
    }
    frame = std::span(data, static_cast<size_t>(header->captured_length));
    return 1;
#else
    return SCE_NET_ERROR_EOPNOTSUPP;
#endif
}

int PacketCapture::send(std::span<const uint8_t> frame) {
#ifdef _WIN32
    if (frame.empty() || frame.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        return SCE_NET_ERROR_EINVAL;
    if (npcap().sendpacket(impl->capture, frame.data(), static_cast<int>(frame.size())) != 0) {
        LOG_ERROR("NetPS capture: transmission failed: {}", npcap().geterr(impl->capture));
        return SCE_NET_ERROR_EIO;
    }
    return 0;
#else
    (void)frame;
    return SCE_NET_ERROR_EOPNOTSUPP;
#endif
}

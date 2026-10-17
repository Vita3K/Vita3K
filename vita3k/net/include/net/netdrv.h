// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mem/ptr.h>
#include <net/types.h>

#include <cstddef>
#include <cstdint>

enum NetDriverEvent : uint32_t {
    NET_DRIVER_EVENT_STATUS = 0,
    NET_DRIVER_EVENT_LINK_UP = 1,
    NET_DRIVER_EVENT_LINK_DOWN = 2,
    NET_DRIVER_EVENT_RESUMED = 0x20,
};

enum NetDriverStatus : uint32_t {
    NET_DRIVER_STATUS_STARTED = 1,
    NET_DRIVER_STATUS_STOPPED = 2,
    NET_DRIVER_STATUS_RECEIVED = 4,
    NET_DRIVER_STATUS_ERROR = 8,
};

enum NetDriverControl : uint32_t {
    NET_DRIVER_CTL_GET_LINK = 0x40200001,
    NET_DRIVER_CTL_GET_PROMISCUOUS = 0x40200002,
    NET_DRIVER_CTL_SET_LINK = 0x60200001,
    NET_DRIVER_CTL_SET_PROMISCUOUS = 0x60200002,
    NET_DRIVER_CTL_SET_MTU = 0x61000002,
};

enum NetDriverLink : uint32_t {
    NET_DRIVER_LINK_UP = 0x01,
    NET_DRIVER_LINK_FULL_DUPLEX = 0x02,
    NET_DRIVER_LINK_AUTO = 0x04,
    NET_DRIVER_LINK_10M = 0x10,
    NET_DRIVER_LINK_100M = 0x20,
    NET_DRIVER_LINK_1000M = 0x40,
    NET_DRIVER_LINK_ANY = 0x77,
};

enum NetDriverCapabilities : uint32_t {
    NET_DRIVER_CAPABILITIES_ETHER = 0xe0000,
};

enum NetDriverType : uint32_t {
    NET_DRIVER_TYPE_ETHER = 1,
};

enum NetDriverError : uint32_t {
    NET_DRIVER_ERROR_NOT_READY = 0x80411682,
};

constexpr uint64_t NET_DRIVER_EVENT(uint32_t event, uint32_t argument) {
    return (static_cast<uint64_t>(argument) << 32) | event;
}

struct NetDriverBuffer {
    Ptr<uint8_t> allocation_start;
    Ptr<uint8_t> allocation_end;
    Ptr<uint8_t> data;
    Ptr<uint8_t> end;
    Ptr<NetDriverBuffer> next;
};

struct NetDriverPacket {
    uint32_t checksum_flags;
    uint32_t reserved0;
    uint32_t length;
    uint32_t allocation_size;
    uint32_t release_time_ms;
    uint32_t emulation_flags;
    uint32_t sequence_number;
    uint32_t reserved1;
    Ptr<NetDriverBuffer> buffer;
    Ptr<NetDriverPacket> next;
    Ptr<NetDriverPacket> prev;
};

struct NetDriver;
struct SceNetPsDriverContext;

using NetDriverAllocate = Ptr<void>(Ptr<NetDriver>, uint32_t, uint32_t);
using NetDriverFree = int(Ptr<NetDriver>, Ptr<void>);
using NetDriverAllocateRx = Ptr<NetDriverPacket>(Ptr<NetDriver>, uint32_t, uint32_t);
using NetDriverAppendBuffer = Ptr<NetDriverBuffer>(Ptr<NetDriver>, Ptr<NetDriverPacket>, uint32_t, uint32_t);
using NetDriverReleaseTx = void(Ptr<NetDriver>, Ptr<NetDriverPacket>);
using NetDriverDeliverRx = int(Ptr<NetDriver>, Ptr<NetDriverPacket>);
using NetDriverDequeueTx = Ptr<NetDriverPacket>(Ptr<NetDriver>);
using NetDriverNotify = int(Ptr<NetDriver>, uint64_t, Ptr<const void>, int);
using NetDriverSetMtu = int(Ptr<NetDriver>, uint32_t);
using NetDriverStop = int(Ptr<NetDriver>, Ptr<void>, int);
using NetDriverStart = int(Ptr<NetDriver>, Ptr<void>);
using NetDriverOperation = int(Ptr<NetDriver>, int);
using NetDriverMulticast = int(Ptr<NetDriver>, Ptr<const uint8_t>, uint32_t);
using NetDriverControlFunction = int(Ptr<NetDriver>, uint32_t, Ptr<int>, uint32_t);

struct NetDriver {
    Ptr<NetDriver> next;
    Ptr<NetDriver> prev;
    Ptr<NetDriverAllocate> allocate;
    Ptr<NetDriverFree> free;
    Ptr<NetDriverAllocateRx> allocate_rx;
    Ptr<NetDriverAppendBuffer> append_buffer;
    Ptr<NetDriverReleaseTx> release_tx;
    Ptr<NetDriverDeliverRx> deliver_rx;
    Ptr<NetDriverDequeueTx> dequeue_tx;
    Ptr<NetDriverNotify> notify;
    Ptr<NetDriverSetMtu> set_mtu;
    uint32_t reserved2[2];
    Ptr<SceNetPsDriverContext> context;
    Ptr<NetDriverStop> stop;
    Ptr<NetDriverStart> start;
    Ptr<NetDriverOperation> open;
    Ptr<NetDriverOperation> close;
    Ptr<NetDriverOperation> kick_tx;
    Ptr<NetDriverMulticast> multicast;
    Ptr<NetDriverControlFunction> control;
    uint32_t capabilities;
    uint32_t type;
    SceNetEtherAddr mac;
    uint16_t padding;
    uint32_t mtu;
    uint32_t prefix;
    Ptr<void> private_data;
    uint32_t tx_bytes, tx_packets, tx_broadcast_bytes, tx_broadcast_packets;
    uint32_t tx_multicast_bytes, tx_multicast_packets, tx_errors, tx_drops;
    uint32_t rx_bytes, rx_packets, rx_broadcast_bytes, rx_broadcast_packets;
    uint32_t rx_multicast_bytes, rx_multicast_packets, rx_drops, rx_errors;
};

static_assert(sizeof(NetDriverBuffer) == 20);
static_assert(offsetof(NetDriverBuffer, data) == 8);
static_assert(offsetof(NetDriverBuffer, next) == 16);
static_assert(sizeof(NetDriverPacket) == 44);
static_assert(offsetof(NetDriverPacket, length) == 8);
static_assert(offsetof(NetDriverPacket, buffer) == 32);
static_assert(offsetof(NetDriverPacket, next) == 36);
static_assert(sizeof(NetDriver) == 0xb0);
static_assert(offsetof(NetDriver, next) == 0);
static_assert(offsetof(NetDriver, prev) == 4);
static_assert(offsetof(NetDriver, allocate) == 8);
static_assert(offsetof(NetDriver, free) == 12);
static_assert(offsetof(NetDriver, allocate_rx) == 0x10);
static_assert(offsetof(NetDriver, append_buffer) == 20);
static_assert(offsetof(NetDriver, set_mtu) == 40);
static_assert(offsetof(NetDriver, context) == 0x34);
static_assert(offsetof(NetDriver, stop) == 0x38);
static_assert(offsetof(NetDriver, control) == 0x50);
static_assert(offsetof(NetDriver, mac) == 0x5c);
static_assert(offsetof(NetDriver, mtu) == 0x64);
static_assert(offsetof(NetDriver, private_data) == 0x6c);
static_assert(offsetof(NetDriver, tx_bytes) == 0x70);
static_assert(offsetof(NetDriver, rx_bytes) == 0x90);

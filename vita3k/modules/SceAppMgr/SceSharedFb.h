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

#include <kernel/types.h>
#include <mem/ptr.h>
#include <module/module.h>

#include <array>
#include <cstddef>
#include <cstdint>

struct SharedFbInfo {
    Ptr<void> base;
    SceInt32 size = 0;
    std::array<std::uint8_t, 64> update{};
    SceInt8 vsync = 0;
    std::array<std::uint8_t, 15> reserved{};
};
static_assert(sizeof(SharedFbInfo) == 0x58);

struct SceSharedFbCreate {
    SceSize AllocMemSize = 0;
    SceUInt32 creationArgument = 0;
    std::array<std::uint8_t, 16> reserved{};
};
static_assert(sizeof(SceSharedFbCreate) == 24);

struct SharedFbUpdateInfo {
    Ptr<void> base;
    SceUInt32 reserved0 = 0;
    SceUInt32 depth_offset = 0;
    std::array<SceUInt32, 4> reserved1{};
    SceUInt32 pitch = 0;
    SceInt32 width = 0;
    SceInt32 height = 0;
    SceInt32 format = 0;
    SceUInt32 sync_id = 0;
    std::array<SceUInt32, 4> reserved2{};
};
static_assert(sizeof(SharedFbUpdateInfo) == 64);
static_assert(offsetof(SharedFbUpdateInfo, pitch) == 28);
static_assert(offsetof(SharedFbUpdateInfo, width) == 32);
static_assert(offsetof(SharedFbUpdateInfo, height) == 36);
static_assert(offsetof(SharedFbUpdateInfo, format) == 40);
static_assert(offsetof(SharedFbUpdateInfo, sync_id) == 44);

DECL_EXPORT(SceUID, _sceSharedFbOpen, SceInt32 index, SceUInt32 sdkVersion);
DECL_EXPORT(int, sceSharedFbBegin, SceUID fbId, Ptr<SharedFbInfo> info);
DECL_EXPORT(int, sceSharedFbClose, SceUID fbId);
DECL_EXPORT(SceUID, sceSharedFbCreate, SceInt32 index, Ptr<const SceSharedFbCreate> param);
DECL_EXPORT(int, sceSharedFbDelete, SceUID fbId);
DECL_EXPORT(int, sceSharedFbEnd, SceUID fbId);
DECL_EXPORT(int, sceSharedFbGetInfo, SceUID fbId, Ptr<SharedFbInfo> info);
DECL_EXPORT(int, sceSharedFbGetRenderingInfo, SceUID pid);
DECL_EXPORT(int, sceSharedFbGetShellRenderPort);
DECL_EXPORT(int, sceSharedFbUpdateProcess);
DECL_EXPORT(int, sceSharedFbUpdateProcessBegin, SceUID fbId, Ptr<const void> info, Ptr<SceUInt32> processCount);
DECL_EXPORT(int, sceSharedFbUpdateProcessEnd);

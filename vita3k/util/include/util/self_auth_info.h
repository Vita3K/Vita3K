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

#include <util/types.h>

#include <cstddef>

union SceSelfAuthBits {
    SceUInt64 bits[4];
    SceUInt8 bytes[0x20];
};

struct SceSelfAuthSecret {
    SceUInt32 data[4];
};

struct SceSelfAuthInfo {
    SceUInt64 programAuthorityId;
    SceUInt64 spfsoInfo;
    SceSelfAuthBits capability;
    SceSelfAuthBits attribute;
    SceSelfAuthSecret sharedSecret0;
    SceUInt32 klicensee[4];
    SceUInt8 sharedSecret2[0x10];
    SceUInt32 sharedSecret3[4];
};

inline uint32_t get_self_access_level(const SceSelfAuthInfo &auth_info) {
    const auto &capability = auth_info.capability.bytes;
    return uint32_t(capability[0]) | (uint32_t(capability[1]) << 8) | (uint32_t(capability[2]) << 16) | (uint32_t(capability[3]) << 24);
}

inline bool is_system_access_level(const uint32_t level) {
    return level == 0x40 || level == 0x80;
}

static_assert(sizeof(SceSelfAuthBits) == 0x20);
static_assert(sizeof(SceSelfAuthSecret) == 0x10);
static_assert(sizeof(SceSelfAuthInfo) == 0x90);
static_assert(offsetof(SceSelfAuthInfo, capability) == 0x10);
static_assert(offsetof(SceSelfAuthInfo, attribute) == 0x30);

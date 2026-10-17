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
#include <optional>

// The program authority ID of unsafe homebrew, which doesn't run at game level
inline constexpr uint64_t UNSAFE_HOMEBREW_AUTH_ID = 0x2F00000000000001ULL;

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

// Whether the SELF has a capability, numbered from the top bit of the first byte
inline bool has_self_capability(const SceSelfAuthInfo &auth_info, const unsigned int bit) {
    return auth_info.capability.bytes[bit >> 3] & (1U << (7 - (bit & 7)));
}

inline bool is_system_access_level(const uint32_t level) {
    return level == 0x40 || level == 0x80;
}

// The access level HENkaku gives a homebrew SELF, which has no capabilities of its own: an authority ID
// of vita-make-fself's homebrew range gets the system level 0x40 when it is unsafe (bit 0), and a
// system one, like SceShell's that VitaShell uses, gets it always. No value for any other ID.
inline std::optional<uint32_t> get_homebrew_access_level(const uint64_t auth_id) {
    if ((auth_id & ~3ULL) == 0x2F00000000000000ULL)
        return (auth_id & 1) ? 0x40 : 0x20;
    if ((auth_id >> 56) == 0x28)
        return 0x40;
    return std::nullopt;
}

static_assert(sizeof(SceSelfAuthBits) == 0x20);
static_assert(sizeof(SceSelfAuthSecret) == 0x10);
static_assert(sizeof(SceSelfAuthInfo) == 0x90);
static_assert(offsetof(SceSelfAuthInfo, capability) == 0x10);
static_assert(offsetof(SceSelfAuthInfo, attribute) == 0x30);

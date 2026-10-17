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

#include <mem/ptr.h>
#include <rtc/rtc.h>
#include <util/types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace np {

#define SCE_NP_ONLINEID_MIN_LENGTH 3
#define SCE_NP_ONLINEID_MAX_LENGTH 16

struct SceNpOnlineId {
    char data[SCE_NP_ONLINEID_MAX_LENGTH];
    char term;
    char dummy[3];
};
static_assert(sizeof(SceNpOnlineId) == 0x14, "SceNpOnlineId is an invalid size");

#define SCE_NP_AVATAR_URL_MAX_LENGTH 127
struct SceNpAvatarUrl {
    char data[SCE_NP_AVATAR_URL_MAX_LENGTH];
    char term;
};
static_assert(sizeof(SceNpAvatarUrl) == 0x80, "SceNpAvatarUrl is an invalid size");

struct SceNpIdOptParam {
    SceUChar8 domain[2];
    SceUChar8 country[2];
    char platformType[4];
};
static_assert(sizeof(SceNpIdOptParam) == 0x8, "SceNpIdOptParam is an invalid size");

struct SceNpId {
    SceNpOnlineId handle;
    SceNpIdOptParam opt;
    SceInt8 isIdValid;
    SceUChar8 reserved[7];
};
static_assert(sizeof(SceNpId) == 0x24, "SceNpId is an invalid size");

constexpr std::uint32_t NP_MANAGER_PANEL_NONE = 0;
constexpr std::uint32_t NP_MANAGER_PANEL_COLOR = 1;
constexpr std::uint32_t NP_MANAGER_PANEL_IMAGE = 2;

struct NpCachedMyProfileFile {
    SceNpId npId;
    SceNpOnlineId onlineId;
    SceNpAvatarUrl avatarUrl;
    SceUInt32 panelBgc;
    SceUInt32 panelType;
    SceUChar8 reserved2[4];
    char panelUrl[128];
    SceUChar8 reserved3[4];
};
static_assert(sizeof(NpCachedMyProfileFile) == 0x148, "NpCachedMyProfileFile is an invalid size");
static_assert(offsetof(NpCachedMyProfileFile, onlineId) == 0x24);
static_assert(offsetof(NpCachedMyProfileFile, avatarUrl) == 0x38);
static_assert(offsetof(NpCachedMyProfileFile, panelBgc) == 0xB8);
static_assert(offsetof(NpCachedMyProfileFile, panelType) == 0xBC);
static_assert(offsetof(NpCachedMyProfileFile, reserved2) == 0xC0);
static_assert(offsetof(NpCachedMyProfileFile, panelUrl) == 0xC4);
static_assert(offsetof(NpCachedMyProfileFile, reserved3) == 0x144);

struct CommunicationID {
    char data[9];
    char term;
    std::uint8_t num;
    char dummy;
};

inline bool operator==(const CommunicationID &lhs, const CommunicationID &rhs) {
    return (strncmp(lhs.data, rhs.data, 9) == 0) && (lhs.num == rhs.num);
}

struct CommunicationConfig {
    Ptr<CommunicationID> comm_id;
    Ptr<void> unk0;
    Ptr<void> unk1;
};

#define SCE_NP_COMMUNICATION_PASSPHRASE_SIZE (128)
struct SceNpCommunicationPassphrase {
    SceUChar8 data[SCE_NP_COMMUNICATION_PASSPHRASE_SIZE];
};

#define SCE_NP_TUS_MAX_CTX_NUM (32)

enum SceNpTssStatusCodeType : SceInt32 {
    SCE_NP_TSS_STATUS_TYPE_OK = 0,
    SCE_NP_TSS_STATUS_TYPE_PARTIAL = 1,
    SCE_NP_TSS_STATUS_TYPE_NOT_MODIFIED = 2
};

struct SceNpTssDataStatus {
    SceRtcTick lastModified;
    SceInt32 statusCodeType;
    SceSize contentLength;
};
static_assert(sizeof(SceNpTssDataStatus) == 0x10);

constexpr auto SCE_NP_TROPHY_INVALID_TROPHY_ID = -1;

enum class NpTrophyError {
    TROPHY_ERROR_NONE = 0,
    TROPHY_CONTEXT_EXIST = 1,
    TROPHY_CONTEXT_FILE_NON_EXIST = 2,
    TROPHY_ID_INVALID = 3,
    TROPHY_ALREADY_UNLOCKED = 4,
    TROPHY_PLATINUM_IS_UNBREAKABLE = 5, // Platinum is unbreakable
    TROPHY_INVALID_TRP = 6,
    TROPHY_PERSISTENCE_FAILED = 7,
};

} // namespace np

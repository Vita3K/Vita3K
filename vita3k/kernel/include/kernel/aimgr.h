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

#include <array>
#include <cstdint>

enum SceSblError : uint32_t {
    SCE_SBL_ERROR_AIMGR_IDSTORAGE = 0x800f0c05u,
    SCE_SBL_ERROR_AIMGR_INVALID_ARG = 0x800f0c16u,
    SCE_SBL_ERROR_AIMGR_BAD_DIGEST = 0x800f0c27u,
    SCE_SBL_ERROR_AIMGR_FAILED = 0x800f0c28u,
    SCE_SBL_ERROR_AIMGR_KEY_NOT_READY = 0x800f0c29u
};

struct AimgrTokenInput {
    std::array<uint8_t, 16> nonce{};
    std::array<uint8_t, 16> console_id{};
    std::array<uint8_t, 80> certificate_payload{};
    uint64_t timestamp{};
    std::array<uint8_t, 16> parameters{};
};

struct AimgrTokenKeys {
    std::array<uint8_t, 16> aes{};
    std::array<uint8_t, 64> hmac{};
};

struct AimgrCertificateKeys {
    std::array<uint8_t, 32> cmac{};
    std::array<uint8_t, 16> tag_decryption{};
};

using AimgrCertificate = std::array<uint8_t, 512>;
using AimgrCertificatePayload = std::array<uint8_t, 80>;
using AimgrToken = std::array<uint8_t, 512>;

// Requires effective hardware-derived keys; successful verification does not establish console identity.
int32_t aimgrVerifyCertificate(const char *export_name, const AimgrCertificate &certificate, const AimgrCertificateKeys &keys, AimgrCertificatePayload &payload);
// Only formats and authenticates a token; it does not verify the certificate.
int32_t aimgrBuildUnverifiedToken(const char *export_name, const AimgrTokenInput &input, const AimgrTokenKeys &keys, AimgrToken &output);
int32_t aimgrCreatePassPhrase(const char *export_name, const uint32_t *parameters, void *pass_phrase);

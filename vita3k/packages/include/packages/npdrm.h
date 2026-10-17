// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>

struct SceNpDrmLicense {
    std::int16_t version; // -1 Vita (free), 0 PSP, 1 PSP on Vita
    std::int16_t version_flags;
    std::uint16_t license_type;
    std::int16_t license_flags; // 0x400: no ECDSA check
    std::uint64_t account_id; // 0 for free content
    char content_id[0x30];
    char key_table[0x10];
    char key1[0x10];
    std::uint64_t start_time;
    std::uint64_t expiration_time;
    char ecdsa_signature[0x28];
    std::int64_t flags;
    char key2[0x10];
    char reserved[0x10];
    char open_psid[0x10];
    char reserved2[0x10];
    char cmd56_handshake_part[0x14];
    int debug_upgradable;
    int reserved3;
    std::int32_t sku_flag;
    char rsa_signature[0x100];
};

static_assert(sizeof(SceNpDrmLicense) == 0x200);

struct SceNpDrmActivationData {
    std::int16_t act_type;
    std::int16_t version_flag;
    std::int32_t version;
    std::uint64_t account_id;
    std::uint8_t primary_key_table[0x80][0x10];
    std::uint8_t reserved[0x40];
    std::uint8_t openpsid[0x10];
    std::uint8_t reserved2[0x10];
    std::uint64_t start_time;
    std::uint64_t expiration_time;
    std::uint8_t secondary_key_table[0x65][0x10];
    std::uint8_t rsa_signature[0x100];
    std::uint8_t reserved3[0x40];
    std::uint8_t ecdsa_signature[0x28];
};

static_assert(sizeof(SceNpDrmActivationData) == 0x1038);
static_assert(offsetof(SceNpDrmActivationData, account_id) == 0x08);
static_assert(offsetof(SceNpDrmActivationData, primary_key_table) == 0x10);
static_assert(offsetof(SceNpDrmActivationData, openpsid) == 0x850);
static_assert(offsetof(SceNpDrmActivationData, start_time) == 0x870);
static_assert(offsetof(SceNpDrmActivationData, secondary_key_table) == 0x880);
static_assert(offsetof(SceNpDrmActivationData, rsa_signature) == 0xED0);
static_assert(offsetof(SceNpDrmActivationData, ecdsa_signature) == 0x1010);

struct NpDrmActivationCache {
    SceNpDrmActivationData data;
    unsigned char encryptionPadding[8];
};

namespace npdrm {

enum class RsaKey {
    Vita,
    GameCard,
    Psp,
};

bool initialize_activation(const std::filesystem::path &vita_fs_path, std::uint64_t account_id,
    int console_product_code, std::uint16_t console_product_sub_code);
bool activation_valid(const std::filesystem::path &vita_fs_path);
bool rif_requires_activation(const SceNpDrmLicense &license);
std::optional<std::array<std::uint8_t, 16>> derive_native_rif_key(const SceNpDrmLicense &license);
bool verify_act_dat_signature(const SceNpDrmActivationData &data);
bool verify_rsa_sha256(std::span<const std::uint8_t> signed_data,
    std::span<const std::uint8_t, 0x100> signature, RsaKey key);
bool verify_ecdsa_sha1(std::span<const std::uint8_t> signed_data,
    std::span<const std::uint8_t, 0x28> signature);
} // namespace npdrm

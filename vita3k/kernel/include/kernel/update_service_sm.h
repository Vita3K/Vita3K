// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <vector>

enum class UpdateServiceSmCommand : uint32_t {
    VerifyUpdateList = 0x00010002,
    CheckUpdateEntry = 0x00020002,
    VerifyEncIs = 0x00030002,
    VerifySpkg = 0x00040002,
    DmaCopyScatter = 0x00050002,
    SnvsWriteSectors = 0x00060002,
    SnvsReadSectors = 0x00070002,
    SnvsWriteStatus = 0x00080002,
    SnvsReadStatus = 0x00090002,
    VerifyEncId = 0x000A0002,
    SnvsSectorProtocol = 0x000B0002,
    SnvsHeaderProtocol = 0x000C0002,
    AuthenticateKeyslot15 = 0x000D0002,
};

enum SceSblUpdateServiceSmError : uint32_t {
    SCE_SBL_ERROR_UPD_VERIFY_FAILED = 0x800F0027u,
    SCE_SBL_ERROR_UPD_KEY_NOT_FOUND = 0x800F002Fu,
    SCE_SBL_ERROR_UPD_OUT_OF_RANGE = 0x800F0202u,
    SCE_SBL_ERROR_UPD_DMA_IO = 0x800F0205u,
    SCE_SBL_ERROR_UPD_NO_MEMORY = 0x800F020Cu,
    SCE_SBL_ERROR_UPD_INVALID_VALUE = 0x800F0216u,
    SCE_SBL_ERROR_UPD_INVALID_ADDR = 0x800F0222u,
    SCE_SBL_ERROR_UPD_BAD_HEADER = 0x800F0224u,
    SCE_SBL_ERROR_UPD_PREPARE_FAILED = 0x800F0226u,
    SCE_SBL_ERROR_UPD_BAD_DIGEST = 0x800F0227u,
    SCE_SBL_ERROR_UPD_NOT_READY = 0x800F0229u,
    SCE_SBL_ERROR_UPD_TARGET_MISMATCH = 0x800F0231u,
    SCE_SBL_ERROR_UPD_VERSION_FLOOR = 0x800F0236u,
    SCE_SBL_ERROR_UPD_HW_REV_FLOOR = 0x800F0237u,
};

struct UpdateServiceSpkgMetadata {
    uint32_t spkg_type{};
    uint32_t version{};
    uint64_t final_size{};
    uint64_t decrypted_size{};
    uint64_t chunk_offset{};
    uint64_t chunk_size{};
    uint32_t chunk_index{};
    uint32_t chunk_count{};
    uint32_t qa_flags{};
    uint32_t target_flags{};
};

namespace update_service_sm {
// Parses the envelope only; this does not authenticate the package signature.
int32_t inspect_spkg_header(std::span<const uint8_t> header_prefix, uint64_t package_size, UpdateServiceSpkgMetadata &metadata);
// Verifies the CF RSA signature and required section HMACs; device/version policy is separate.
int32_t verify_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata);
// Verifies a type-27 version-launch package with its distinct secure-module key profile.
int32_t verify_version_launch_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata);
// Verifies the package and builds the UpdateMgr output buffer: CF header, two records, and decrypted chunk data.
int32_t extract_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata, std::vector<uint8_t> &extracted);
// Same extraction output using the type-27 version-launch secure-module key profile.
int32_t extract_version_launch_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata, std::vector<uint8_t> &extracted);
} // namespace update_service_sm

static_assert(static_cast<uint32_t>(UpdateServiceSmCommand::VerifySpkg) == 0x00040002);
static_assert(SCE_SBL_ERROR_UPD_BAD_DIGEST == 0x800F0227u);

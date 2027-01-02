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

#include <io/io.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <module/module.h>

#include <mem/functions.h>
#include <packages/license.h>
#include <packages/npdrm.h>
#include <regmgr/functions.h>
#include <util/bytes.h>

#include "SceNpDrm.h"

#include <fmt/format.h>
#include <spdlog/fmt/bin_to_hex.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <string>

struct NpDrmCheckActDataOpt {
    Ptr<SceUInt64> start_time;
    Ptr<SceUInt64> expiration_time;
    SceUInt64 padding;
};

static_assert(sizeof(NpDrmCheckActDataOpt) == 16, "NpDrmCheckActDataOpt size mismatch");

enum SceNpDrmErrorCode : uint32_t {
    SCE_NPDRM_SUCCESS = 0,
    SCE_NPDRM_ERROR_INVALID_ARGUMENT = 0x80870001,
    SCE_NPDRM_ERROR_NOT_DEVELOPMENT_UNIT = 0x80870003,
    SCE_NPDRM_ERROR_INVALID_SIGNATURE = 0x80870004,
    SCE_NPDRM_ERROR_INVALID_FORMAT = 0x80870005,
    SCE_NPDRM_ERROR_NOT_ACTIVATED = 0x80870006,
    SCE_NPDRM_ERROR_ACCOUNT_MISMATCH = 0x80870008,
    SCE_NPDRM_ERROR_OPEN_PSID_MISMATCH = 0x80870009,
    SCE_NPDRM_ERROR_GAMECARD_AUTH_FAILED = 0x8087000A,
    SCE_NPDRM_ERROR_ACTIVATION_TYPE_MISMATCH = 0x80870007,
};

constexpr SceInt32 VITA_ACTIVATION_TYPE = 4;

static std::optional<SceUInt64> get_emulated_account_id(RegMgrState &regmgr_state, const char *export_name) {
    const auto account_id_info = regmgr::get_value_info(regmgr_state, "/CONFIG/NP/", "account_id");
    if (!account_id_info) {
        return std::nullopt;
    }
    if (account_id_info->type != REG_TYPE_BIN || account_id_info->size != sizeof(SceUInt64)) {
        LOG_ERROR("{}: RegMgr /CONFIG/NP/account_id has unexpected type or size ({}, {})",
            export_name, static_cast<int>(account_id_info->type), account_id_info->size);
        return std::nullopt;
    }

    std::array<uint8_t, sizeof(SceUInt64)> account_id_bytes{};
    if (!regmgr::get_bin_value(regmgr_state, "/CONFIG/NP/", "account_id",
            account_id_bytes.data(), static_cast<uint32_t>(account_id_bytes.size()))) {
        LOG_ERROR("{}: failed to read RegMgr /CONFIG/NP/account_id", export_name);
        return std::nullopt;
    }

    SceUInt64 account_id = 0;
    for (size_t i = 0; i < account_id_bytes.size(); ++i)
        account_id |= static_cast<SceUInt64>(account_id_bytes[i]) << (i * 8);
    return account_id;
}

bool verify_rif_rsa_signature(const SceNpDrmLicense &license, const std::array<uint8_t, 512> &signed_data,
    npdrm::RsaKey key) {
    return npdrm::verify_rsa_sha256(
        std::span<const uint8_t>(signed_data.data(), 256),
        std::span<const uint8_t, 0x100>(reinterpret_cast<const uint8_t *>(license.rsa_signature), 0x100), key);
}

static bool verify_rif_ecdsa_signature(const SceNpDrmLicense &license) {
    return npdrm::verify_ecdsa_sha1(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&license), 112),
        std::span<const uint8_t, 0x28>(reinterpret_cast<const uint8_t *>(license.ecdsa_signature), 0x28));
}

static SceNpDrmErrorCode verify_rif_signature(const SceNpDrmLicense &license, SceUInt32 license_size, bool vita, const char *export_name) {
    const auto flags = byte_swap(license.license_flags);
    if (flags & 0x100)
        vita = true;

    std::array<uint8_t, sizeof(SceNpDrmLicense)> signed_data{};
    std::memcpy(signed_data.data(), &license, std::min<size_t>(license_size, signed_data.size()));

    if ((flags & 0x400) && license.license_flags) {
        if (license_size < sizeof(SceNpDrmLicense)
            || !verify_rif_rsa_signature(license, signed_data, npdrm::RsaKey::GameCard)) {
            return byte_swap(license.license_type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        }
        return SCE_NPDRM_SUCCESS;
    }

    if (license.license_flags) {
        if (!vita) {
            if (!verify_rif_ecdsa_signature(license)) {
                return SCE_NPDRM_ERROR_INVALID_SIGNATURE;
            }
            return SCE_NPDRM_SUCCESS;
        }
        if (license_size < sizeof(SceNpDrmLicense))
            return byte_swap(license.license_type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        SceUInt64 flags2{};
        std::memcpy(&flags2, signed_data.data() + offsetof(SceNpDrmLicense, flags), sizeof(flags2));
        flags2 &= ~0x0100000000000000ULL;
        std::memcpy(signed_data.data() + offsetof(SceNpDrmLicense, flags), &flags2, sizeof(flags2));
        if (!verify_rif_rsa_signature(license, signed_data, npdrm::RsaKey::Vita)) {
            return byte_swap(license.license_type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        }
        return SCE_NPDRM_SUCCESS;
    }

    if (license_size < sizeof(SceNpDrmLicense)
        || !verify_rif_rsa_signature(license, signed_data, npdrm::RsaKey::Psp)) {
        return byte_swap(license.license_type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
    }
    return SCE_NPDRM_SUCCESS;
}

static SceUInt64 rif_time_to_filetime(SceUInt64 raw_time, bool start_time) {
    if (!raw_time)
        return start_time ? 63113871600000000ULL : 0x7FFFFFFFFFFFFFFFULL;

    auto time = byte_swap(raw_time);
    if (time != 0x7FFFFFFFFFFFFFFFULL)
        time = time * 1000 + 62135596800000000ULL;
    return time;
}

EXPORT(int, _sceNpDrmCheckActData, Ptr<SceInt32> act_type, Ptr<SceInt32> version_flag,
    Ptr<SceUInt64> account_id, Ptr<const NpDrmCheckActDataOpt> user_args) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!user_args || !is_valid_addr_len(mem, user_args.address(), sizeof(NpDrmCheckActDataOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    NpDrmCheckActDataOpt options{};
    if (!read_guest_memory(mem, user_args.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    constexpr SceInt32 activation_version_flag = 0;
    const auto configured_account_id = get_emulated_account_id(emuenv.regmgr, export_name);
    if (!configured_account_id || !*configured_account_id) {
        return RET_ERROR(SCE_NPDRM_ERROR_NOT_ACTIVATED);
    }
    const SceUInt64 emulated_account_id = *configured_account_id;
    constexpr SceUInt64 activation_start_time = 0;
    constexpr SceUInt64 activation_expiration_time = 0x7FFFFFFFFFFFFFFFULL;
    const auto write_output = [&mem](auto destination, const auto &value) {
        if (!destination)
            return true;
        return is_valid_addr_len(mem, destination.address(), sizeof(value))
            && write_guest_memory(mem, destination.address(), &value, sizeof(value));
    };

    if (!write_output(act_type, VITA_ACTIVATION_TYPE)
        || !write_output(version_flag, activation_version_flag)
        || !write_output(account_id, emulated_account_id)
        || !write_output(options.start_time, activation_start_time)
        || !write_output(options.expiration_time, activation_expiration_time))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmCheckDrmReset) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmGetFixedRifName, Ptr<char> rif_name, uint64_t account_id) {
    if (!rif_name)
        return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;

    const auto fixed_rif_name = format_rif_file_name(account_id, 1);
    if (!fixed_rif_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    for (size_t i = 0; i <= fixed_rif_name->size(); ++i) {
        if (!Ptr<char>(rif_name.address() + i).valid(mem))
            return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);
    }
    std::memcpy(rif_name.get(mem), fixed_rif_name->c_str(), fixed_rif_name->size() + 1);
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmGetRifInfo, Ptr<const void> license_address, SceUInt32 license_size,
    SceInt32 check_sign, Ptr<const NpDrmGetRifInfoOpt> user_args) {
    if (!license_address || !user_args)
        return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, user_args.address(), sizeof(NpDrmGetRifInfoOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    NpDrmGetRifInfoOpt options{};
    if (!read_guest_memory(mem, user_args.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const auto valid_output = [&mem](const auto destination, size_t size) {
        return !destination || is_valid_addr_len(mem, destination.address(), size);
    };
    if (!valid_output(options.content_id, sizeof(SceNpDrmLicense::content_id))
        || !valid_output(options.account_id, sizeof(SceUInt64))
        || !valid_output(options.license_version, sizeof(SceInt32))
        || !valid_output(options.drm_type, sizeof(SceInt32))
        || !valid_output(options.flags, sizeof(SceInt32))
        || !valid_output(options.sku_flags, sizeof(SceUInt32))
        || !valid_output(options.start_time, sizeof(SceUInt64))
        || !valid_output(options.expiration_time, sizeof(SceUInt64))
        || !valid_output(options.extended_flags, sizeof(SceUInt64)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (license_size <= 151 || license_size < offsetof(SceNpDrmLicense, flags) + sizeof(SceUInt64)) {
        const SceInt32 drm_type = 0;
        if (options.drm_type && !write_guest_memory(mem, options.drm_type.address(), &drm_type, sizeof(drm_type)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return RET_ERROR(SCE_NPDRM_ERROR_INVALID_SIGNATURE);
    }

    SceNpDrmLicense license{};
    const auto bytes_to_read = std::min<size_t>(license_size, sizeof(license));
    if (!is_valid_addr_len(mem, license_address.address(), bytes_to_read))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!read_guest_memory(mem, license_address.address(), &license, bytes_to_read))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const bool fake_aid = is_no_npdrm_fake_aid(license.account_id);

    const auto signature_result = check_sign
        ? verify_rif_signature(license, license_size,
              license_size >= sizeof(license) && byte_swap(license.license_type) != 0, export_name)
        : SCE_NPDRM_SUCCESS;
    if (signature_result != SCE_NPDRM_SUCCESS && !fake_aid) {
        const SceInt32 drm_type = 0;
        if (options.drm_type && !write_guest_memory(mem, options.drm_type.address(), &drm_type, sizeof(drm_type)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return RET_ERROR(signature_result);
    }

    const auto license_flags = byte_swap(license.license_flags);
    const auto drm_type = static_cast<SceInt32>(license_flags & 0xFF);
    const bool short_license = !byte_swap(license.license_type) || license_size < sizeof(license);
    const auto sku_flags = short_license ? 0u : byte_swap(static_cast<SceUInt32>(license.sku_flag));
    SceInt32 result_flags = ((license_flags & 0x2000) || sku_flags == 1) ? 1 : 0;
    if (byte_swap(license.flags) & 1)
        result_flags |= 2;
    if (license_flags & 0x100)
        result_flags |= 0x10000;
    if (license_flags & 0x400)
        result_flags |= 0x20000;

    const SceInt32 license_version = byte_swap(license.version);
    const SceUInt64 account_id = license.account_id;
    const SceUInt64 start_time = rif_time_to_filetime(license.start_time, true);
    const SceUInt64 expiration_time = rif_time_to_filetime(license.expiration_time, false);
    const SceUInt64 extended_flags = (!short_license || ((license_flags & 0x1000) && license.expiration_time && license_size > 159))
        ? byte_swap(license.flags) & ~1ULL
        : 0;

    SceNpDrmErrorCode validation_result = signature_result;
    if (validation_result == SCE_NPDRM_SUCCESS) {
        if ((license_flags & 0xFD) && drm_type != 13)
            validation_result = SCE_NPDRM_ERROR_INVALID_FORMAT;
        else if (license_flags & 0x100)
            validation_result = short_license ? SCE_NPDRM_ERROR_INVALID_FORMAT : SCE_NPDRM_ERROR_OPEN_PSID_MISMATCH;
        else if (license_flags & 0x400)
            validation_result = SCE_NPDRM_ERROR_GAMECARD_AUTH_FAILED;
        else if (!drm_type)
            validation_result = SCE_NPDRM_ERROR_NOT_DEVELOPMENT_UNIT;
        else if (drm_type != 13 && !(license_flags & 0x400)) {
            const auto activation_account_id = get_emulated_account_id(emuenv.regmgr, export_name);
            if (!activation_account_id || !*activation_account_id) {
                validation_result = SCE_NPDRM_ERROR_NOT_ACTIVATED;
            } else if (account_id != *activation_account_id) {
                validation_result = SCE_NPDRM_ERROR_ACCOUNT_MISMATCH;
            } else if (VITA_ACTIVATION_TYPE < license_version) {
                validation_result = SCE_NPDRM_ERROR_ACTIVATION_TYPE_MISMATCH;
            }
        }
    }

    const auto write_output = [&mem](const auto destination, const auto &value) {
        return !destination || write_guest_memory(mem, destination.address(), &value, sizeof(value));
    };
    const auto write_rif_info = [&](SceUInt64 output_account_id, SceInt32 output_flags,
                                    SceUInt32 output_sku_flags, SceUInt64 output_start_time,
                                    SceUInt64 output_expiration_time, SceUInt64 output_extended_flags) {
        return (!options.content_id || write_guest_memory(mem, options.content_id.address(), license.content_id, sizeof(license.content_id)))
            && write_output(options.account_id, output_account_id)
            && write_output(options.license_version, license_version)
            && write_output(options.drm_type, drm_type)
            && write_output(options.flags, output_flags)
            && write_output(options.sku_flags, output_sku_flags)
            && write_output(options.start_time, output_start_time)
            && write_output(options.expiration_time, output_expiration_time)
            && write_output(options.extended_flags, output_extended_flags);
    };

    if (validation_result != SCE_NPDRM_SUCCESS && fake_aid) {
        const auto fake_sku_flags = byte_swap(static_cast<SceUInt32>(license.sku_flag));
        const SceUInt32 reported_sku_flags = fake_sku_flags == 1 || fake_sku_flags == 3 ? 3 : 0;
        SceInt32 reported_flags = 0;
        if (license_flags & 0x200)
            reported_flags |= 1;
        if (license_flags & 0x100)
            reported_flags |= 0x10000;
        if (byte_swap(license.flags) & 1)
            reported_flags |= 2;

        if (!write_rif_info(0, reported_flags, reported_sku_flags, 0,
                0x7FFFFFFFFFFFFFFFULL, byte_swap(license.flags) & ~1ULL))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return SCE_NPDRM_SUCCESS;
    }

    if (!write_rif_info(account_id, result_flags, sku_flags, start_time, expiration_time, extended_flags))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return validation_result == SCE_NPDRM_SUCCESS
        ? SCE_NPDRM_SUCCESS
        : RET_ERROR(validation_result);
}

EXPORT(int, _sceNpDrmGetRifName, Ptr<char> rif_name, uint64_t account_id) {
    if (!rif_name)
        return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;

    const auto account_rif_name = format_rif_file_name(account_id, 0);
    if (!account_rif_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    for (size_t i = 0; i <= account_rif_name->size(); ++i) {
        if (!Ptr<char>(rif_name.address() + i).valid(mem))
            return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);
    }
    std::memcpy(rif_name.get(mem), account_rif_name->c_str(), account_rif_name->size() + 1);
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmGetRifNameForInstall, Ptr<char> rif_name, Ptr<const SceNpDrmLicense> license_address, SceUInt32 is_fixed) {
    if (!rif_name || !license_address || is_fixed > 1)
        return RET_ERROR(SCE_NPDRM_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    constexpr auto license_header_size = offsetof(SceNpDrmLicense, key_table);
    if (!is_valid_addr_len(mem, license_address.address(), license_header_size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceNpDrmLicense license{};
    if (!read_guest_memory(mem, license_address.address(), &license, license_header_size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const bool no_npdrm_fake_aid = is_no_npdrm_fake_aid(license.account_id);
    std::string rif_name_value;
    uint64_t format_account_id = 0;
    uint64_t format_kind = 0;
    if (no_npdrm_fake_aid || is_fixed) {
        if (is_fixed && !no_npdrm_fake_aid && !byte_swap(license.license_type))
            return RET_ERROR(SCE_NPDRM_ERROR_INVALID_FORMAT);
        const auto parameters = get_rif_file_name_parameters(license);
        format_account_id = parameters.account_id;
        format_kind = parameters.kind;
        const auto formatted_name = format_rif_file_name(format_account_id, format_kind);
        if (!formatted_name)
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        rif_name_value = *formatted_name;
    } else {
        const auto content_id_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
        const auto content_id_size = static_cast<size_t>(content_id_end - std::begin(license.content_id));
        if (content_id_size != 36 || license.content_id[6] != '-' || license.content_id[16] != '_'
            || license.content_id[19] != '-'
            || !std::all_of(std::begin(license.content_id), content_id_end, [](unsigned char c) {
                   return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
               }))
            return RET_ERROR(SCE_NPDRM_ERROR_INVALID_FORMAT);
        rif_name_value = fmt::format("{}.rif", std::string(license.content_id, content_id_end));
    }

    if (!is_valid_addr_len(mem, rif_name.address(), rif_name_value.size() + 1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!write_guest_memory(mem, rif_name.address(), rif_name_value.c_str(), rif_name_value.size() + 1))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmPresetRifProvisionalFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmRemoveActData) {
    return UNIMPLEMENTED();
}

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

/**
 * @file sce_types.h
 * @brief SCE metadata types embedded into SCE binaries
 */

#pragma once

#include <packages/npdrm.h>

#include <emuenv/state.h>

#include <util/log.h>

#include <array>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>

struct RifFileNameParameters {
    uint64_t account_id;
    uint64_t kind;
};

struct License {
    std::map<std::string, SceNpDrmLicense> rif;
};

bool validate_zrif(const std::string &zRIF);
bool decode_zrif(const std::string &zRIF, std::array<uint8_t, 512> &license);
std::optional<std::string> format_rif_file_name(uint64_t account_id, uint64_t kind);
bool is_no_npdrm_fake_aid(uint64_t aid);
RifFileNameParameters get_rif_file_name_parameters(const SceNpDrmLicense &license);
bool open_license(const fs::path &license_path, SceNpDrmLicense &license_buf);
std::optional<fs::path> find_license_for_content_id(const fs::path &directory, const std::string &content_id);
bool migrate_legacy_licenses(const fs::path &vita_fs_path);
std::string rif2zrif(std::ifstream &binfile);
bool copy_license(EmuEnvState &emuenv, const fs::path &license_path, const fs::path &destination_directory = {});
bool create_license(EmuEnvState &emuenv, const std::string &zRIF, const fs::path &destination_directory = {});
bool create_license(EmuEnvState &emuenv, const std::array<uint8_t, 512> &license, const fs::path &destination_directory = {}, const fs::path &work_bin_path = {});
void get_license(EmuEnvState &emuenv, const std::string &title_id, const std::string &content_id);

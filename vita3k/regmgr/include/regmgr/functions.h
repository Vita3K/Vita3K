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

#include <regmgr/state.h>

#include <optional>
#include <string>

namespace regmgr {

void init_regmgr(RegMgrState &regmgr, const fs::path &vita_fs_path);

struct NpAccountInfo {
    uint64_t account_id;
    std::string country;
};

// Snapshot the active account without reading past missing or malformed registry values.
std::optional<NpAccountInfo> get_np_account_info(RegMgrState &regmgr);
// Publish the selected profile ID in guest-native (little-endian) binary format.
// A zero ID clears the previous profile's identity if the new one is unavailable.
bool set_np_account_id(RegMgrState &regmgr, uint64_t account_id);

// Getters and setters for binary values
void get_bin_value(RegMgrState &regmgr, const std::string &category, const std::string &name, void *buf, uint32_t bufSize);
void set_bin_value(RegMgrState &regmgr, const std::string &category, const std::string &name, const void *buf, uint32_t bufSize);

// Getters and setters for int values
int32_t get_int_value(RegMgrState &regmgr, const std::string &category, const std::string &name);
void set_int_value(RegMgrState &regmgr, const std::string &category, const std::string &name, const int32_t value);

// Getters and setters for string values
std::string get_str_value(RegMgrState &regmgr, const std::string &category, const std::string &name);
void set_str_value(RegMgrState &regmgr, const std::string &category, const std::string &name, const char *value, const uint32_t bufSize);

// Getters of category and name by id
std::pair<std::string, std::string> get_category_and_name_by_id(const int id, const std::string &export_name);

} // namespace regmgr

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
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace np::trophy {

struct ProgressFileData {
    std::string communication_id;
    std::string title_id;
    std::array<std::array<uint8_t, 16>, 16> title_ids{};
    uint32_t conf_version = 0;
    uint32_t conf_meta_version = 0;
    uint64_t trophy_set_version = 0;
    uint32_t group_count = 0;
    uint32_t trophy_count = 0;
    int32_t platinum_trophy_id = -1;
    uint32_t title_flags = 0x211;
    uint64_t account_id = 0;
    uint64_t title_metadata_revision = 0;
    uint64_t progress_revision = 0;
    uint64_t installed_secure_tick = 0;
    uint64_t installed_local_tick = 0;
    uint64_t modified_secure_tick = 0;
    uint64_t modified_local_tick = 0;
    uint64_t synced_secure_tick = 0;
    uint64_t synced_local_tick = 0;
    uint64_t title_journal_sequence = 0;
    uint64_t transaction_journal_sequence = 0;
    uint32_t group_mask = 0;
    std::array<uint32_t, 4> unlocked_mask{};
    std::array<uint32_t, 4> hidden_mask{};
    std::array<uint32_t, 32> trophy_count_by_group{};
    std::array<uint64_t, 128> unlocked_local_ticks{};
    std::array<uint64_t, 128> unlocked_secure_ticks{};
    std::array<uint32_t, 128> unlocked_flags{};
    uint32_t registration_flags = 0x8000;
    std::array<uint32_t, 128> transaction_slot_flags{};
    uint32_t registration_slot_flags = 2;
    std::array<int32_t, 128> grades{};
    std::array<int32_t, 128> group_ids{};
    std::array<int32_t, 128> platinum_ids{};
    std::array<uint8_t, 20> archive_sha1{};
    std::array<uint8_t, 160> server_tag{};
};

bool decode_legacy_trophy_progress(std::span<const uint8_t> bytes, ProgressFileData &data);
bool decode_title_progress_file(std::span<const uint8_t> bytes, ProgressFileData &data);
bool validate_transaction_progress_file(std::span<const uint8_t> bytes, const std::string &communication_id,
    uint64_t *journal_sequence = nullptr, ProgressFileData *decoded_data = nullptr);
bool encode_native_progress_files(const ProgressFileData &data, std::vector<uint8_t> &title_file,
    std::vector<uint8_t> &transaction_file);
bool encode_user_index_file(std::span<const uint8_t> existing_file, const ProgressFileData &data,
    std::vector<uint8_t> &user_index_file);
bool remove_user_index_file_entries(std::span<const uint8_t> existing_file,
    std::span<const std::string> communication_ids, std::vector<uint8_t> &user_index_file);
bool remove_user_index_file_entry(std::span<const uint8_t> existing_file, std::string_view communication_id,
    std::vector<uint8_t> &user_index_file);

namespace detail {
uint64_t current_trophy_tick();
}

} // namespace np::trophy

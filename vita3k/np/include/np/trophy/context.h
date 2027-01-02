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

#include <np/common.h>
#include <np/trophy/trp_parser.h>
#include <util/fs.h>
#include <util/types.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct IOState;

namespace np::trophy {

template <typename FileExists>
std::string localized_trophy_filename(std::string_view default_name, uint32_t lang, FileExists &&file_exists) {
    const auto extension = default_name.rfind('.');
    if (extension == std::string_view::npos)
        return std::string(default_name);

    auto language = std::to_string(lang);
    if (language.size() < 2)
        language.insert(0, 2 - language.size(), '0');

    auto localized_name = std::string(default_name.substr(0, extension));
    localized_name += "_" + language;
    localized_name += default_name.substr(extension);
    return file_exists(localized_name) ? localized_name : std::string(default_name);
}

using ContextHandle = int32_t;

static constexpr ContextHandle INVALID_CONTEXT_HANDLE = -1;
static constexpr uint32_t MAX_TROPHIES = 128;
static constexpr uint32_t MAX_GROUPS = 32;

// Each bit indicates a trophy unlocked. An uint32_t has total of 32 bits, so divide
// 128 with 32, or 128 >> 5
using TrophyFlagArray = uint32_t[MAX_TROPHIES >> 5];

enum class SceNpTrophyGrade : SceInt32 {
    SCE_NP_TROPHY_GRADE_UNKNOWN = 0,
    SCE_NP_TROPHY_GRADE_PLATINUM = 1,
    SCE_NP_TROPHY_GRADE_GOLD = 2,
    SCE_NP_TROPHY_GRADE_SILVER = 3,
    SCE_NP_TROPHY_GRADE_BRONZE = 4
};

constexpr uint32_t trophy_grade_points(SceNpTrophyGrade grade) {
    switch (grade) {
    case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM: return 0;
    case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD: return 90;
    case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER: return 30;
    case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE: return 15;
    default: return 0;
    }
}

constexpr uint32_t trophy_progress_percentage(uint64_t earned_points, uint64_t total_points) {
    if (total_points == 0 || earned_points == 0)
        return 0;
    if (total_points == earned_points)
        return 100;
    return static_cast<uint32_t>((100ULL * earned_points) / total_points);
}

std::vector<uint8_t> make_trophy_param_ini(const std::string &np_com_id, uint64_t trophy_set_version, uint32_t lang);

struct Context {
    bool valid{ true };
    TRPFile trophy_file;
    CommunicationID comm_id;
    ContextHandle id{};

    SceUID trophy_file_stream{};

    TrophyFlagArray trophy_progress{};
    TrophyFlagArray trophy_availability{}; ///< bit 1 set - hidden
    uint32_t group_count{};
    uint32_t trophy_count{};
    uint32_t group_mask{};
    uint32_t conf_version{};
    uint32_t conf_meta_version{};
    uint64_t trophy_set_version{};
    uint32_t title_flags{ 0x211 };
    uint64_t account_id{};
    uint64_t title_metadata_revision{};
    uint64_t progress_revision{};
    uint64_t installed_secure_tick{};
    uint64_t installed_local_tick{};
    uint64_t modified_secure_tick{};
    uint64_t modified_local_tick{};
    uint64_t synced_secure_tick{};
    uint64_t synced_local_tick{};
    uint64_t title_journal_sequence{};
    uint64_t transaction_journal_sequence{};

    std::array<uint32_t, MAX_GROUPS> trophy_count_by_group{};
    std::array<int32_t, MAX_TROPHIES> trophy_group_ids{};
    std::array<int32_t, MAX_TROPHIES> platinum_trophy_links{};

    std::array<uint64_t, MAX_TROPHIES> unlocked_local_timestamps{};
    std::array<uint64_t, MAX_TROPHIES> unlocked_secure_timestamps{};
    std::array<uint32_t, MAX_TROPHIES> unlocked_flags{};
    uint32_t registration_flags{ 0x8000 };
    std::array<uint32_t, MAX_TROPHIES> transaction_slot_flags{};
    uint32_t registration_slot_flags{ 2 };
    std::array<SceNpTrophyGrade, MAX_TROPHIES> trophy_kinds{};
    std::array<uint8_t, 20> trophy_archive_sha1{};
    std::array<uint8_t, 160> server_tag{};
    std::array<std::array<uint8_t, 16>, 16> trophy_title_ids{};

    int32_t platinum_trophy_id{ SCE_NP_TROPHY_INVALID_TROPHY_ID };

    std::string trophy_progress_output_file_path;
    std::string trophy_detail_xml;

    uint32_t lang{ 1 };

    IOState *io{};
    fs::path vita_fs_path;

    bool save_trophy_progress_file();
    bool save_trophy_user_index_file();
    bool remove_trophy_user_index_entry();
    bool remove_trophy_user_index_entries(std::span<const std::string> communication_ids);
    bool load_trophy_progress_file(const std::vector<uint8_t> &progress_file);
    bool load_legacy_trophy_progress_file(const std::vector<uint8_t> &progress_file,
        bool preserve_static_metadata = false);
    bool migrate_legacy_trophy_progress_file(const std::vector<uint8_t> &progress_file,
        std::string *error_message = nullptr);
    bool move_legacy_trophy_progress_file_to_backup(std::string *error_message = nullptr);

    int copy_file_data_from_trophy_file(const char *filename, void *buffer, SceSize *size);
    int install_trophy_conf(IOState *io, const fs::path &vita_fs_path, const std::string &np_com_id);
    bool init_info_from_conf(const std::string &trophy_conf);
    bool init_info_from_trp();
    bool unlock_trophy(int32_t id, np::NpTrophyError *err, uint64_t unlocked_secure_tick,
        uint64_t unlocked_local_tick, const bool force_unlock = false);

    bool is_trophy_hidden(const uint32_t &trophy_index);
    bool is_trophy_unlocked(const uint32_t &trophy_index) const;
    bool is_platinum_requirement_met();
    int total_trophy_unlocked();
    uint32_t get_progress_percentage(std::optional<int32_t> group_id = std::nullopt) const;
    bool get_trophy_details(const int32_t id, std::string &name, std::string &detail);
    bool get_trophy_set(std::string &name, std::string &detail);

    explicit Context(const CommunicationID &comm_id, IOState *io, const SceUID trophy_stream,
        const std::string &output_progress_path);
    explicit Context();
};

} // namespace np::trophy

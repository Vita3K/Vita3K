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

#include <v3kn/account.h>
#include <v3kn/state.h>
#include <v3kn/storage.h>

#include <config/state.h>
#include <emuenv/state.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/state.h>

#include <np/trophy/collection.h>
#include <np/trophy/progress_files.h>
#include <np/trophy/trophy_mount.h>

#include <packages/sfo.h>
#include <regmgr/functions.h>

#include <boost/algorithm/string/trim.hpp>

#include <util/fs.h>
#include <util/log.h>
#include <util/net_utils.h>

#include <miniz.h>
#include <nlohmann/json.hpp>
#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <utility>

static bool valid_trophy_context(const np::trophy::Context &context) {
    if (context.group_count > np::trophy::MAX_GROUPS || context.trophy_count == 0
        || context.trophy_count > np::trophy::MAX_TROPHIES)
        return false;

    for (const auto group_count : context.trophy_count_by_group) {
        if (group_count > context.trophy_count)
            return false;
    }
    return true;
}

static bool store_legacy_trophy_progress(EmuEnvState &emuenv, const std::string &id,
    const std::vector<uint8_t> &bytes, time_t last_updated, std::string &error_message) {
    const auto &user_id = emuenv.io.user_id;
    if (!np::trophy::detail::is_plain_component(user_id) || !np::trophy::detail::is_plain_component(id)) {
        error_message = "The Trophy user or title ID is invalid.";
        return false;
    }

    const auto directory = emuenv.vita_fs_path / "ux0" / "user" / fs_utils::utf8_to_path(user_id)
        / "trophy" / "data" / fs_utils::utf8_to_path(id);
    const auto progress_file = directory / "TROPUSR.DAT";
    const auto temporary_file = directory / "TROPUSR_v3kn_tmp.DAT";
    const auto backup_file = directory / "TROPUSR_v3kn_backup.DAT";
    const auto remove_temporary_file = [&] {
        std::error_code cleanup_error;
        fs::remove(temporary_file, cleanup_error);
        if (cleanup_error)
            LOG_WARN("Could not remove temporary legacy Trophy file for {}: {}", id, cleanup_error.message());
    };
    std::error_code filesystem_error;
    fs::create_directories(directory, filesystem_error);
    if (filesystem_error) {
        error_message = fmt::format("Could not create the legacy Trophy directory: {}", filesystem_error.message());
        return false;
    }
    if (fs::exists(temporary_file, filesystem_error) || filesystem_error
        || fs::exists(backup_file, filesystem_error) || filesystem_error) {
        error_message = "A legacy Trophy temporary or recovery file already exists.";
        return false;
    }

    {
        std::ofstream output(temporary_file, std::ios::binary | std::ios::trunc);
        if (!output) {
            error_message = "Could not create the temporary legacy Trophy file.";
            return false;
        }
        output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        output.flush();
        if (!output) {
            output.close();
            remove_temporary_file();
            error_message = "Could not write the temporary legacy Trophy file.";
            return false;
        }
    }

    const bool had_progress = fs::exists(progress_file, filesystem_error);
    if (filesystem_error) {
        remove_temporary_file();
        error_message = "Could not inspect the existing legacy Trophy file.";
        return false;
    }
    if (had_progress && !fs::is_regular_file(progress_file, filesystem_error)) {
        const auto inspect_error = filesystem_error.message();
        const bool inspect_failed = static_cast<bool>(filesystem_error);
        remove_temporary_file();
        error_message = inspect_failed
            ? fmt::format("Could not inspect the existing legacy Trophy file: {}", inspect_error)
            : "The existing legacy Trophy path is not a regular file.";
        return false;
    }
    if (had_progress) {
        fs::rename(progress_file, backup_file, filesystem_error);
        if (filesystem_error) {
            const auto preserve_error = filesystem_error.message();
            remove_temporary_file();
            error_message = fmt::format("Could not preserve the existing legacy Trophy file: {}", preserve_error);
            return false;
        }
    }

    fs::rename(temporary_file, progress_file, filesystem_error);
    if (filesystem_error) {
        const auto install_error = filesystem_error.message();
        if (had_progress) {
            std::error_code restore_error;
            fs::rename(backup_file, progress_file, restore_error);
            if (restore_error)
                error_message = fmt::format("Could not install legacy Trophy data ({}); recovery also failed: {}", install_error, restore_error.message());
            else
                error_message = fmt::format("Could not install legacy Trophy data: {}", install_error);
        } else {
            error_message = fmt::format("Could not install legacy Trophy data: {}", install_error);
        }
        remove_temporary_file();
        return false;
    }

    if (last_updated > 0) {
        std::error_code timestamp_error;
        fs::last_write_time(progress_file, fs_utils::to_file_time(last_updated), timestamp_error);
        if (timestamp_error)
            LOG_WARN("Could not restore legacy Trophy timestamp for {}: {}", id, timestamp_error.message());
    }
    if (had_progress) {
        std::error_code cleanup_error;
        fs::remove(backup_file, cleanup_error);
        if (cleanup_error)
            LOG_WARN("Legacy Trophy data for {} was saved, but its recovery backup could not be removed: {}", id, cleanup_error.message());
    }
    return true;
}

bool load_and_compute_trophy_stats(EmuEnvState &emuenv, np::trophy::Context &context,
    const std::string &np_com_id, TrophyProgressInfo &trophy_progress_info, std::string *scan_error,
    bool *legacy_progress_migrated, bool *progress_missing) {
    if (scan_error)
        scan_error->clear();
    if (progress_missing)
        *progress_missing = false;
    np::trophy::CollectionSource source;
    source.io = &emuenv.io;
    source.vita_fs_path = emuenv.vita_fs_path;
    source.user_id = emuenv.io.user_id;
    source.lang = static_cast<uint32_t>(emuenv.cfg.sys_lang);
    fs::path modified_path;
    std::string migration_error;
    const auto status = np::trophy::load_collection_progress_context(source, np_com_id, context,
        &modified_path, legacy_progress_migrated, &migration_error);
    if (status == np::trophy::CollectionProgressStatus::Missing) {
        context = np::trophy::Context{};
        trophy_progress_info = {};
        if (progress_missing)
            *progress_missing = true;
        return true;
    }
    if (status != np::trophy::CollectionProgressStatus::Found) {
        if (status == np::trophy::CollectionProgressStatus::Error && scan_error)
            *scan_error = migration_error;
        return false;
    }
    if (!valid_trophy_context(context)) {
        LOG_ERROR("Invalid Trophy progress metadata for {} (trophies={}, groups={})",
            np_com_id, context.trophy_count, context.group_count);
        if (scan_error)
            *scan_error = fmt::format("Trophy progress for {} has invalid metadata.", np_com_id);
        return false;
    }

    trophy_progress_info = {};
    trophy_progress_info.last_updated = fs_utils::to_time_t(fs::last_write_time(modified_path));
    trophy_progress_info.total_count = context.trophy_count;
    for (uint32_t trophy_index = 0; trophy_index < context.trophy_count; ++trophy_index) {
        const auto group_id = context.trophy_group_ids[trophy_index];
        const auto group_key = std::to_string(group_id);
        const auto trophy_id = fmt::format("{:03}", trophy_index);
        auto &group = trophy_progress_info.groups[group_id];
        ++group.total_count;
        if (!context.is_trophy_unlocked(trophy_index))
            continue;
        const auto grade = context.trophy_kinds[trophy_index];
        ++group.unlocked_count;
        group.unlocked_ids.push_back(trophy_id);
        ++trophy_progress_info.unlocked_type_count[group_key][grade];
        trophy_progress_info.unlocked_ids[group_key].push_back(trophy_id);
        ++trophy_progress_info.unlocked_type_count["global"][grade];
        trophy_progress_info.unlocked_ids["global"].push_back(trophy_id);
    }
    for (auto &[group_id, group] : trophy_progress_info.groups) {
        group.progress = context.get_progress_percentage(group_id);
        trophy_progress_info.progress[std::to_string(group_id)] = group.progress;
    }
    trophy_progress_info.progress["global"] = context.get_progress_percentage();
    return true;
}

namespace v3kn {

static bool create_zip_from_directory(const fs::path &directory, const fs::path &zip_path) {
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));

    if (!mz_zip_writer_init_file(&zip, zip_path.string().c_str(), 0)) {
        LOG_ERROR("Failed to init zip writer");
        return false;
    }

    try {
        for (auto &entry : fs::recursive_directory_iterator(directory)) {
            if (!entry.is_regular_file())
                continue;

            fs::path file_path = entry.path();
            fs::path rel_path = fs::relative(file_path, directory);

            if (!mz_zip_writer_add_file(
                    &zip,
                    rel_path.generic_string().c_str(), // path in the zip
                    file_path.string().c_str(), // source file
                    nullptr,
                    0,
                    MZ_BEST_SPEED)) { // fast compression
                LOG_ERROR("Failed to add file {}", file_path.string());
                mz_zip_writer_end(&zip);
                return false;
            }
        }
    } catch (const fs::filesystem_error &) {
        mz_zip_writer_end(&zip);
        throw;
    }

    if (!mz_zip_writer_finalize_archive(&zip)) {
        LOG_ERROR("Failed to finalize zip");
        mz_zip_writer_end(&zip);
        return false;
    }

    mz_zip_writer_end(&zip);
    return true;
}

static bool extract_zip_to_directory(const fs::path &zip_path, const fs::path &output_dir) {
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));

    if (!mz_zip_reader_init_file(&zip, zip_path.string().c_str(), 0)) {
        LOG_ERROR("Failed to init zip reader");
        return false;
    }

    int file_count = (int)mz_zip_reader_get_num_files(&zip);
    const auto normalized_output = output_dir.lexically_normal();

    for (int i = 0; i < file_count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            LOG_ERROR("Failed to stat file {}", i);
            mz_zip_reader_end(&zip);
            return false;
        }

        std::string filename = stat.m_filename;
        std::replace(filename.begin(), filename.end(), '\\', '/');
        const auto entry_path = fs_utils::utf8_to_path(filename);
        const auto out_path = (normalized_output / entry_path).lexically_normal();
        const auto relative_path = out_path.lexically_relative(normalized_output);
        // Reject Windows drive paths and alternate data streams on every host platform.
        if (filename.find(':') != std::string::npos || entry_path.has_root_path() || relative_path.empty()
            || relative_path.has_root_path() || *relative_path.begin() == ".."
            || (!stat.m_is_directory && relative_path == ".")) {
            LOG_ERROR("Rejecting savedata ZIP entry escaping the output directory: {}", stat.m_filename);
            mz_zip_reader_end(&zip);
            return false;
        }

        if (stat.m_is_directory) {
            fs::create_directories(out_path);
            continue;
        }

        fs::create_directories(out_path.parent_path());

        if (!mz_zip_reader_extract_to_file(&zip, i, out_path.string().c_str(), 0)) {
            LOG_ERROR("Failed to extract {}", stat.m_filename);
            mz_zip_reader_end(&zip);
            return false;
        }
    }

    mz_zip_reader_end(&zip);
    return true;
}

static void reset_progress(StorageState &storage_state) {
    storage_state.progress = 0.f;
    storage_state.bytes_done = 0;
    storage_state.remaining = 0;
    storage_state.progress_done_timestamp = 0;
    storage_state.please_wait_timestamp = 0;
    storage_state.please_wait_done.store(false);
    storage_state.operation_finished.store(false);
    storage_state.progress_state.canceled = false;
}

std::atomic_bool trophy_sync_running{ false };
std::atomic_uint64_t trophy_sync_request_generation{ 0 };
std::mutex trophy_sync_state_mutex;
constexpr uint32_t kTrophySyncXmlVersion = 2;
constexpr uint32_t kTrophySyncStateVersion = 3;

struct TrophySyncState {
    time_t last_sync = 0;
    std::unordered_set<std::string> pending_ids;
};

bool valid_trophy_id(const std::string &id) {
    return id.size() == 12 && id[9] == '_'
        && std::all_of(id.begin(), id.end(), [](unsigned char character) {
               return std::isalnum(character) || character == '_' || character == '-';
           })
        && std::isdigit(static_cast<unsigned char>(id[10])) && std::isdigit(static_cast<unsigned char>(id[11]));
}

fs::path trophy_sync_state_path(const EmuEnvState &emuenv) {
    return emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "trophy_sync.xml";
}

bool load_trophy_sync_state(const EmuEnvState &emuenv, TrophySyncState &state, std::string &error_message) {
    state = {};
    error_message.clear();
    const auto path = trophy_sync_state_path(emuenv);
    std::error_code filesystem_error;
    const bool exists = fs::exists(path, filesystem_error);
    if (filesystem_error) {
        error_message = fmt::format("Could not inspect Trophy sync state: {}", filesystem_error.message());
        return false;
    }
    if (!exists) {
        return false;
    }

    pugi::xml_document document;
    const auto path_utf8 = fs_utils::path_to_utf8(path);
    if (!document.load_file(path_utf8.c_str())) {
        return false;
    }
    const auto root = document.child("trophy_sync");
    if (!root || root.attribute("version").as_uint() != kTrophySyncStateVersion) {
        return false;
    }

    state.last_sync = static_cast<time_t>(root.attribute("last_sync").as_ullong());
    for (const auto &node : root.child("pending").children("npcom")) {
        const std::string id = node.attribute("id").as_string();
        if (valid_trophy_id(id))
            state.pending_ids.insert(id);
    }
    return true;
}

bool save_trophy_sync_state(const EmuEnvState &emuenv, const TrophySyncState &state, std::string &error_message) {
    error_message.clear();
    const auto path = trophy_sync_state_path(emuenv);
    std::error_code filesystem_error;
    fs::create_directories(path.parent_path(), filesystem_error);
    if (filesystem_error) {
        error_message = fmt::format("Could not create Trophy sync state directory: {}", filesystem_error.message());
        return false;
    }

    pugi::xml_document document;
    auto root = document.append_child("trophy_sync");
    root.append_attribute("version").set_value(kTrophySyncStateVersion);
    root.append_attribute("last_sync").set_value(static_cast<unsigned long long>(state.last_sync));
    auto pending = root.append_child("pending");
    for (const auto &id : state.pending_ids)
        pending.append_child("npcom").append_attribute("id").set_value(id.c_str());

    const auto path_utf8 = fs_utils::path_to_utf8(path);
    if (!document.save_file(path_utf8.c_str())) {
        error_message = "Could not save Trophy sync state.";
        return false;
    }
    return true;
}

TrophySync make_trophy_sync(const TrophyProgressInfo &progress) {
    TrophySync result{};
    result.last_updated = progress.last_updated;
    if (const auto it = progress.progress.find("global"); it != progress.progress.end())
        result.progress = it->second;
    if (const auto it = progress.unlocked_ids.find("global"); it != progress.unlocked_ids.end())
        result.unlocked_ids = it->second;
    if (const auto it = progress.unlocked_type_count.find("global"); it != progress.unlocked_type_count.end()) {
        const auto &counts = it->second;
        const auto count = [&counts](np::trophy::SceNpTrophyGrade grade) {
            const auto found = counts.find(grade);
            return found == counts.end() ? 0u : found->second;
        };
        result.platinum = count(np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM);
        result.gold = count(np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD);
        result.silver = count(np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER);
        result.bronze = count(np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE);
    }
    return result;
}

TrophySync make_trophy_sync(const np::trophy::Context &context, time_t last_updated) {
    TrophySync result{};
    result.last_updated = last_updated;
    for (uint32_t id = 0; id < context.trophy_count; ++id) {
        if (!context.is_trophy_unlocked(id))
            continue;
        const auto trophy_id = fmt::format("{:03}", id);
        result.unlocked_ids.push_back(trophy_id);
        switch (context.trophy_kinds[id]) {
        case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM: ++result.platinum; break;
        case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD: ++result.gold; break;
        case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER: ++result.silver; break;
        case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE: ++result.bronze; break;
        default: break;
        }
    }
    result.progress = context.get_progress_percentage();
    return result;
}

static bool has_unlocked_trophies_missing_from(const TrophySync &source, const TrophySync &other) {
    return std::any_of(source.unlocked_ids.begin(), source.unlocked_ids.end(),
        [&other](const std::string &trophy_id) {
            return std::find(other.unlocked_ids.begin(), other.unlocked_ids.end(), trophy_id)
                == other.unlocked_ids.end();
        });
}

static bool merge_unlocked_trophies(np::trophy::Context &destination, const np::trophy::Context &source) {
    const auto shared_trophy_count = std::min(destination.trophy_count, source.trophy_count);
    for (uint32_t trophy_id = shared_trophy_count; trophy_id < source.trophy_count; ++trophy_id)
        if (source.is_trophy_unlocked(trophy_id))
            return false;

    for (uint32_t trophy_id = 0; trophy_id < shared_trophy_count; ++trophy_id) {
        if (!source.is_trophy_unlocked(trophy_id))
            continue;

        if (!destination.is_trophy_unlocked(trophy_id)) {
            destination.trophy_progress[trophy_id >> 5] |= 1u << (trophy_id & 31);
            destination.unlocked_local_timestamps[trophy_id] = source.unlocked_local_timestamps[trophy_id];
            destination.unlocked_secure_timestamps[trophy_id] = source.unlocked_secure_timestamps[trophy_id];
            destination.unlocked_flags[trophy_id] = source.unlocked_flags[trophy_id];
            destination.transaction_slot_flags[trophy_id] = source.transaction_slot_flags[trophy_id];
            continue;
        }

        const auto earliest_tick = [](uint64_t current, uint64_t other) {
            if (current == 0)
                return other;
            if (other == 0)
                return current;
            return std::min(current, other);
        };
        destination.unlocked_local_timestamps[trophy_id] = earliest_tick(
            destination.unlocked_local_timestamps[trophy_id], source.unlocked_local_timestamps[trophy_id]);
        destination.unlocked_secure_timestamps[trophy_id] = earliest_tick(
            destination.unlocked_secure_timestamps[trophy_id], source.unlocked_secure_timestamps[trophy_id]);
    }

    destination.progress_revision = std::max(destination.progress_revision, source.progress_revision);
    destination.modified_secure_tick = std::max(destination.modified_secure_tick, source.modified_secure_tick);
    destination.modified_local_tick = std::max(destination.modified_local_tick, source.modified_local_tick);
    destination.synced_secure_tick = std::max(destination.synced_secure_tick, source.synced_secure_tick);
    destination.synced_local_tick = std::max(destination.synced_local_tick, source.synced_local_tick);
    return true;
}

static bool local_trophy_context_is_more_complete(const np::trophy::Context &local,
    const np::trophy::Context &remote) {
    if (local.trophy_set_version != remote.trophy_set_version)
        return local.trophy_set_version > remote.trophy_set_version;
    return local.trophy_count >= remote.trophy_count;
}

static bool load_local_trophy_progress(EmuEnvState &emuenv, const std::string &id,
    std::map<std::string, TrophySync> &progress, std::string &scan_error) {
    np::trophy::Context context{};
    TrophyProgressInfo stats{};
    std::string migration_error;
    if (load_and_compute_trophy_stats(emuenv, context, id, stats, &migration_error)) {
        auto local = make_trophy_sync(stats);
        if (!local.unlocked_ids.empty())
            progress.emplace(id, std::move(local));
    } else if (!migration_error.empty()) {
        scan_error = std::move(migration_error);
        return false;
    }
    return true;
}

bool collect_local_trophy_progress(EmuEnvState &emuenv, std::map<std::string, TrophySync> &progress,
    std::string &scan_error) {
    progress.clear();
    scan_error.clear();
    for (const char *device_name : { "ur0", "ux0" }) {
        const auto data_path = emuenv.vita_fs_path / device_name / "user" / emuenv.io.user_id / "trophy" / "data";
        if (!fs::is_directory(data_path))
            continue;
        std::error_code iterator_error;
        for (fs::directory_iterator entry(data_path, iterator_error), end; entry != end; entry.increment(iterator_error)) {
            if (iterator_error) {
                LOG_ERROR("Failed to scan Trophy data directory {}: {}", fs_utils::path_to_utf8(data_path), iterator_error.message());
                break;
            }
            if (!entry->is_directory())
                continue;
            const auto id = entry->path().filename().string();
            if (!valid_trophy_id(id) || progress.contains(id))
                continue;
            if (!load_local_trophy_progress(emuenv, id, progress, scan_error))
                return false;
        }
    }
    return true;
}

static bool get_active_trophy_account_id(EmuEnvState &emuenv, uint64_t &account_id, std::string &error_message) {
    account_id = 0;
    error_message.clear();
    const auto account_id_info = regmgr::get_value_info(emuenv.regmgr, "/CONFIG/NP/", "account_id");
    if (!account_id_info) {
        LOG_WARN("RegMgr /CONFIG/NP/account_id is unavailable; trophy progress will use account ID 0");
        return true;
    }
    if (account_id_info->type != REG_TYPE_BIN || account_id_info->size != sizeof(account_id)) {
        error_message = fmt::format("RegMgr /CONFIG/NP/account_id has unexpected type or size ({}, {})",
            static_cast<int>(account_id_info->type), account_id_info->size);
        return false;
    }

    std::array<uint8_t, sizeof(account_id)> account_id_bytes{};
    if (!regmgr::get_bin_value(emuenv.regmgr, "/CONFIG/NP/", "account_id",
            account_id_bytes.data(), static_cast<uint32_t>(account_id_bytes.size()))) {
        error_message = "Failed to read RegMgr /CONFIG/NP/account_id";
        return false;
    }
    for (size_t i = 0; i < account_id_bytes.size(); ++i)
        account_id |= static_cast<uint64_t>(account_id_bytes[i]) << (i * 8);
    return true;
}

static bool init_sync_context(EmuEnvState &emuenv, const std::string &id, np::trophy::Context &context,
    std::string &error_message);

static bool read_trophy_progress_context(EmuEnvState &emuenv, const std::string &id,
    np::trophy::Context &context, fs::path &modified_path) {
    std::string error_message;
    if (!init_sync_context(emuenv, id, context, error_message)) {
        LOG_ERROR("Could not retrieve the active account ID for Trophy progress {}: {}", id, error_message);
        return false;
    }

    np::trophy::CollectionSource source;
    source.io = &emuenv.io;
    source.vita_fs_path = emuenv.vita_fs_path;
    source.user_id = emuenv.io.user_id;
    source.lang = static_cast<uint32_t>(emuenv.cfg.sys_lang);
    const auto status = np::trophy::load_collection_progress_context(
        source, id, context, &modified_path, nullptr, &error_message);
    if (status != np::trophy::CollectionProgressStatus::Found) {
        if (status == np::trophy::CollectionProgressStatus::Error)
            LOG_ERROR("Could not load Trophy progress for {}: {}", id, error_message);
        return false;
    }
    if (!valid_trophy_context(context)) {
        LOG_ERROR("Invalid Trophy progress metadata for {} (trophies={}, groups={})",
            id, context.trophy_count, context.group_count);
        return false;
    }
    return true;
}

struct TemporaryPathCleanup {
    fs::path path;

    ~TemporaryPathCleanup() {
        if (path.empty())
            return;
        std::error_code error;
        fs::remove_all(path, error);
        if (error)
            LOG_WARN("Could not remove temporary Trophy sync path {}: {}", fs_utils::path_to_utf8(path), error.message());
    }
};

static bool read_binary_file(const fs::path &path, std::vector<uint8_t> &bytes) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    return !input.bad();
}

static bool has_trophy_pfs_data(const fs::path &directory) {
    const auto pfs_directory = directory / "sce_pfs";
    return fs::is_directory(pfs_directory) && fs::is_regular_file(pfs_directory / "files.db");
}

static bool load_trophy_pfs_files(EmuEnvState &emuenv, const std::string &id, const fs::path &directory,
    std::vector<uint8_t> *title_bytes, std::vector<uint8_t> &transaction_bytes, std::string &error_message) {
    if (!has_trophy_pfs_data(directory)) {
        error_message = fmt::format("Trophy data for {} is missing PFS data.", id);
        return false;
    }

    np::trophy::detail::TrophyMount mount(emuenv.io, directory, "trophy_dat0:", id);
    if (!mount) {
        error_message = fmt::format("Could not mount Trophy PFS data for {}.", id);
        return false;
    }

    const auto read_mounted_file = [&](const char *filename, std::vector<uint8_t> &bytes) {
        const auto path = fmt::format("trophy_dat0:{}", filename);
        int open_error = 0;
        if (!read_file_to_buffer(emuenv.io, path.c_str(), emuenv.vita_fs_path, bytes,
                "v3kn_trophy_sync", 4 * 1024 * 1024, &open_error, true)) {
            error_message = fmt::format("Could not read {} from Trophy PFS for {} (open error {}).",
                filename, id, open_error);
            return false;
        }
        return true;
    };

    if (title_bytes && !read_mounted_file("TRPTITLE.DAT", *title_bytes))
        return false;
    return read_mounted_file("TRPTRANS.DAT", transaction_bytes);
}

static bool init_sync_context(EmuEnvState &emuenv, const std::string &id, np::trophy::Context &context,
    std::string &error_message) {
    context = np::trophy::Context{};
    context.io = &emuenv.io;
    context.vita_fs_path = emuenv.vita_fs_path;
    context.trophy_progress_output_file_path = "trophy_dat0:";
    std::copy_n(id.begin(), 9, context.comm_id.data);
    context.comm_id.term = '_';
    context.comm_id.num = static_cast<uint8_t>((id[10] - '0') * 10 + id[11] - '0');
    return get_active_trophy_account_id(emuenv, context.account_id, error_message);
}

static bool load_native_trophy_archive(EmuEnvState &emuenv, const std::string &id,
    const fs::path &archive_directory, np::trophy::Context &context, std::string &error_message) {
    std::vector<uint8_t> title_bytes;
    std::vector<uint8_t> transaction_bytes;
    if (!load_trophy_pfs_files(emuenv, id, archive_directory, &title_bytes, transaction_bytes, error_message))
        return false;

    if (!init_sync_context(emuenv, id, context, error_message))
        return false;
    if (!context.load_trophy_progress_file(title_bytes) || !valid_trophy_context(context)) {
        error_message = fmt::format("Trophy archive for {} contains invalid TRPTITLE.DAT.", id);
        return false;
    }

    np::trophy::ProgressFileData transaction_data{};
    uint64_t transaction_sequence = 0;
    if (!np::trophy::validate_transaction_progress_file(
            transaction_bytes, id, &transaction_sequence, &transaction_data)) {
        error_message = fmt::format("Trophy archive for {} contains invalid TRPTRANS.DAT.", id);
        return false;
    }
    context.transaction_journal_sequence = transaction_sequence;
    context.registration_flags = transaction_data.registration_flags;
    context.registration_slot_flags = transaction_data.registration_slot_flags;
    context.transaction_slot_flags = transaction_data.transaction_slot_flags;
    for (uint32_t trophy = 0; trophy < context.trophy_count; ++trophy) {
        if (transaction_data.unlocked_flags[trophy] != 0)
            context.unlocked_flags[trophy] = transaction_data.unlocked_flags[trophy];
    }
    return true;
}

static bool install_downloaded_trophy_archive(EmuEnvState &emuenv, const std::string &id,
    const fs::path &staged_directory, np::trophy::Context &context, std::string &error_message) {
    std::lock_guard progress_lock(emuenv.io.trophy_progress_mutex);
    const auto target_directory = np::trophy::detail::trophy_title_data_directory(
        emuenv.vita_fs_path, emuenv.io.user_id, id);
    auto backup_directory = target_directory;
    backup_directory += ".v3kn-backup";
    std::error_code filesystem_error;
    if (fs::exists(backup_directory, filesystem_error) || filesystem_error) {
        error_message = fmt::format("A Trophy recovery backup already exists for {}.", id);
        return false;
    }
    fs::create_directories(target_directory.parent_path(), filesystem_error);
    if (filesystem_error) {
        error_message = fmt::format("Could not prepare Trophy data directory for {}: {}", id, filesystem_error.message());
        return false;
    }

    const bool had_target = fs::exists(target_directory, filesystem_error);
    if (filesystem_error) {
        error_message = fmt::format("Could not inspect local Trophy data for {}: {}", id, filesystem_error.message());
        return false;
    }
    if (had_target) {
        fs::rename(target_directory, backup_directory, filesystem_error);
        if (filesystem_error) {
            error_message = fmt::format("Could not preserve local Trophy data for {}: {}", id, filesystem_error.message());
            return false;
        }
    }

    fs::rename(staged_directory, target_directory, filesystem_error);
    if (filesystem_error) {
        const auto install_error = filesystem_error.message();
        if (had_target) {
            std::error_code restore_error;
            fs::rename(backup_directory, target_directory, restore_error);
            if (restore_error)
                error_message = fmt::format("Could not install remote Trophy data for {} ({}); recovery also failed: {}",
                    id, install_error, restore_error.message());
            else
                error_message = fmt::format("Could not install remote Trophy data for {}: {}", id, install_error);
        } else {
            error_message = fmt::format("Could not install remote Trophy data for {}: {}", id, install_error);
        }
        return false;
    }

    if (!context.save_trophy_progress_file()) {
        std::error_code restore_error;
        fs::remove_all(target_directory, restore_error);
        if (!restore_error && had_target)
            fs::rename(backup_directory, target_directory, restore_error);
        if (restore_error)
            error_message = fmt::format("Could not save downloaded Trophy data for {} and recovery failed: {}",
                id, restore_error.message());
        else
            error_message = fmt::format("Could not save downloaded Trophy data for {}.", id);
        return false;
    }

    if (had_target) {
        fs::remove_all(backup_directory, filesystem_error);
        if (filesystem_error)
            LOG_WARN("Downloaded Trophy data for {} was saved, but backup cleanup failed: {}", id, filesystem_error.message());
    }
    return true;
}

void start_trophy_sync_internal(EmuEnvState &emuenv, std::map<std::string, TrophySync> trophy_progress,
    std::atomic<float> &sync_progress, std::atomic<bool> &sync_cancel,
    std::vector<std::string> &sync_downloaded, v3kn::TrophySyncErrorCallback on_error,
    TrophySyncState sync_state, bool automatic_sync) {
    const auto request_generation = trophy_sync_request_generation.load();
    std::map<std::string, TrophySync> local_progress;
    std::string scan_error;
    bool has_full_local_progress = false;
    try {
        if (automatic_sync) {
            if (!trophy_progress.empty()) {
                local_progress = std::move(trophy_progress);
                has_full_local_progress = true;
            } else {
                for (const auto &id : sync_state.pending_ids) {
                    if (!valid_trophy_id(id))
                        continue;
                    if (!load_local_trophy_progress(emuenv, id, local_progress, scan_error)) {
                        LOG_ERROR("V3KN trophy sync scan failed: {}", scan_error);
                        if (on_error)
                            on_error({ .message = scan_error });
                        sync_progress = 1.f;
                        return;
                    }
                }
            }
        } else {
            for (auto &[id, info] : trophy_progress)
                if (valid_trophy_id(id))
                    local_progress.try_emplace(id, std::move(info));
        }
    } catch (const fs::filesystem_error &error) {
        if (on_error)
            on_error({ .message = fmt::format("Could not load local Trophy progress: {}", error.what()) });
        sync_progress = 1.f;
        return;
    }

    bool expected = false;
    if (!trophy_sync_running.compare_exchange_strong(expected, true)) {
        if (on_error)
            on_error({ .message = "A trophy synchronization is already running." });
        sync_progress = 1.f;
        return;
    }

    sync_progress = 0.f;
    sync_cancel = false;
    sync_downloaded.clear();
    std::thread([&emuenv, local_progress = std::move(local_progress), &sync_progress, &sync_cancel,
                    &sync_downloaded, on_error = std::move(on_error), sync_state = std::move(sync_state),
                    automatic_sync, has_full_local_progress, request_generation]() mutable {
        struct RunningGuard {
            EmuEnvState &emuenv;
            uint64_t request_generation;
            ~RunningGuard() {
                trophy_sync_running.store(false);
                if (trophy_sync_request_generation.load() != request_generation)
                    v3kn::start_trophy_auto_sync(emuenv);
            }
        } running_guard{ emuenv, request_generation };
        const auto fail = [&](const Error &error) {
            LOG_ERROR("V3KN trophy sync: {}", error.message);
            if (on_error)
                on_error(error);
            sync_cancel = true;
            sync_progress = 1.f;
        };

        try {
            const auto user_info = get_v3kn_user_info(emuenv);
            const auto user_id = emuenv.io.user_id;
            if (user_info.token.empty() || user_info.host.empty()) {
                fail({ .message = "No authenticated V3KN account is available." });
                return;
            }
            const auto account_matches = [&] {
                const auto current = get_v3kn_user_info(emuenv);
                return emuenv.io.user_id == user_id && current.host == user_info.host
                    && current.token == user_info.token;
            };
            const auto info_url = get_v3kn_server_url(user_info.host, "v3kn/trophies_info");
            const auto info_response = net_utils::get_web_response_ex(info_url, user_info.token);
            handle_v3kn_status(emuenv, info_response, &user_info);
            if (!info_response.is_success() || info_response.body.starts_with("ERR:")) {
                fail(get_v3kn_error(info_response));
                return;
            }

            pugi::xml_document document;
            bool incomplete = info_response.body.starts_with("WARN:");
            std::map<std::string, TrophySync> remote_progress;
            if (!incomplete && !document.load_string(info_response.body.c_str())) {
                fail({ .message = "The V3KN trophy information response is invalid." });
                return;
            }
            auto trophies = document.child("trophies");
            if (!trophies)
                incomplete = true;
            const bool xml_requires_upgrade = incomplete || !trophies
                || trophies.attribute("version").as_uint() != kTrophySyncXmlVersion;
            if (trophies) {
                for (const auto &node : trophies.children("np")) {
                    const std::string id = node.attribute("commid").as_string();
                    if (!valid_trophy_id(id))
                        continue;
                    TrophySync remote{};
                    remote.last_updated = static_cast<time_t>(node.attribute("last_updated").as_ullong());
                    const auto progress = node.child("progress");
                    remote.progress = progress.attribute("percent").as_uint();
                    for (const auto &unlocked : node.child("unlocked").children("trophy"))
                        remote.unlocked_ids.push_back(unlocked.attribute("id").as_string());
                    remote_progress.emplace(id, std::move(remote));
                }
            }

            std::vector<std::string> to_upload;
            std::vector<std::string> to_download;
            for (const auto &[id, local] : local_progress) {
                if (automatic_sync && !has_full_local_progress
                    && !sync_state.pending_ids.contains(id)
                    && !(remote_progress.contains(id) && remote_progress.at(id).last_updated > sync_state.last_sync))
                    continue;
                const auto remote = remote_progress.find(id);
                if (remote == remote_progress.end()) {
                    to_upload.push_back(id);
                    continue;
                }

                const auto &remote_info = remote->second;
                const bool local_has_unique = has_unlocked_trophies_missing_from(local, remote_info);
                const bool remote_has_unique = has_unlocked_trophies_missing_from(remote_info, local);
                if (xml_requires_upgrade || local_has_unique)
                    to_upload.push_back(id);
                if (remote_has_unique)
                    to_download.push_back(id);
            }
            for (const auto &[id, remote] : remote_progress)
                if (!local_progress.contains(id)
                    && (xml_requires_upgrade || !remote.unlocked_ids.empty())
                    && (!automatic_sync || has_full_local_progress
                        || sync_state.pending_ids.contains(id) || remote.last_updated > sync_state.last_sync)) {
                    to_download.push_back(id);
                    if (xml_requires_upgrade)
                        to_upload.push_back(id);
                }

            size_t total_operations = to_upload.size() + to_download.size();
            size_t completed_operations = 0;
            const auto update_progress = [&] {
                sync_progress = total_operations == 0 ? 1.f
                                                      : static_cast<float>(completed_operations) / static_cast<float>(total_operations);
            };
            for (const auto &id : to_download) {
                if (sync_cancel || !account_matches())
                    break;
                const auto temp_path = emuenv.cache_path / fmt::format("{}.trophy-sync", id);
                TemporaryPathCleanup downloaded_file_cleanup{ temp_path };
                std::error_code stale_download_error;
                fs::remove(temp_path, stale_download_error);
                if (stale_download_error) {
                    fail({ .message = fmt::format(
                               "Could not remove an incomplete previous Trophy download for {}: {}",
                               id, stale_download_error.message()) });
                    return;
                }
                const auto url = get_v3kn_server_url(user_info.host,
                    fmt::format("v3kn/download_file?type=trophy&id={}", id));
                const auto response = net_utils::download_file_ex(url, fs_utils::path_to_utf8(temp_path), {}, user_info.token);
                handle_v3kn_status(emuenv, response, &user_info);
                if (!response.is_success() || response.body.starts_with("ERR:")) {
                    fail(get_v3kn_error(response));
                    return;
                }

                std::vector<uint8_t> bytes;
                if (!read_binary_file(temp_path, bytes)) {
                    fail({ .message = fmt::format("Could not read downloaded trophy progress for {}.", id) });
                    return;
                }
                if (bytes.empty()) {
                    fail({ .message = fmt::format("Downloaded trophy progress for {} is empty or unreadable.", id) });
                    return;
                }

                const bool zipped_archive = bytes.size() >= 2 && bytes[0] == 'P' && bytes[1] == 'K';
                const bool legacy_archive = !zipped_archive;
                bool legacy_progress_upgraded = false;
                const auto target_directory = np::trophy::detail::trophy_title_data_directory(
                    emuenv.vita_fs_path, user_id, id);
                const auto staged_directory = target_directory.parent_path() / fmt::format("{}.v3kn-staging", id);
                TemporaryPathCleanup staged_directory_cleanup{};
                np::trophy::Context remote_context{};
                std::string decode_error;
                if (zipped_archive) {
                    std::error_code stage_error;
                    if (fs::exists(staged_directory, stage_error) || stage_error) {
                        fail({ .message = stage_error
                                ? fmt::format("Could not inspect Trophy archive staging for {}: {}", id, stage_error.message())
                                : fmt::format("A previous Trophy archive staging directory exists for {}. Move or remove it before retrying.", id) });
                        return;
                    }
                    staged_directory_cleanup.path = staged_directory;
                    fs::create_directories(staged_directory, stage_error);
                    if (stage_error || !extract_zip_to_directory(temp_path, staged_directory)) {
                        fail({ .message = fmt::format("Could not extract downloaded Trophy archive for {}.", id) });
                        return;
                    }
                    if (!load_native_trophy_archive(emuenv, id, staged_directory, remote_context, decode_error)) {
                        fail({ .message = decode_error });
                        return;
                    }
                }

                np::trophy::Context local_context{};
                fs::path local_path;
                const bool local_expected = local_progress.contains(id);
                std::error_code local_directory_error;
                const bool local_directory_exists = fs::exists(target_directory, local_directory_error);
                if (local_directory_error) {
                    fail({ .message = fmt::format(
                               "Could not inspect local Trophy data for {}: {}", id, local_directory_error.message()) });
                    return;
                }
                const bool local_exists = local_directory_exists && read_trophy_progress_context(emuenv, id, local_context, local_path);
                if ((local_expected || local_directory_exists) && !local_exists) {
                    fail({ .message = fmt::format("Could not read local Trophy progress for {} before applying the download.", id) });
                    return;
                }

                if (!zipped_archive) {
                    if (!init_sync_context(emuenv, id, remote_context, decode_error)) {
                        fail({ .message = decode_error });
                        return;
                    }
                    const bool native_progress = remote_context.load_trophy_progress_file(bytes);
                    if (!native_progress) {
                        if (local_exists) {
                            remote_context = local_context;
                            if (!remote_context.load_legacy_trophy_progress_file(bytes, true)) {
                                np::trophy::ProgressFileData legacy_data{};
                                if (np::trophy::decode_legacy_trophy_progress(bytes, legacy_data)) {
                                    fail({ .message = fmt::format(
                                               "Downloaded legacy Trophy progress for {} does not match local metadata "
                                               "(local trophies={}, groups={}, conf=0x{:08X}; downloaded trophies={}, groups={}).",
                                               id, remote_context.trophy_count, remote_context.group_count, remote_context.conf_version,
                                               legacy_data.trophy_count, legacy_data.group_count) });
                                } else {
                                    fail({ .message = fmt::format("Downloaded legacy Trophy progress for {} does not match local metadata.", id) });
                                }
                                return;
                            }
                            legacy_progress_upgraded = true;
                        } else if (!remote_context.load_legacy_trophy_progress_file(bytes)) {
                            fail({ .message = fmt::format("Downloaded Trophy progress for {} is invalid.", id) });
                            return;
                        } else {
                            legacy_progress_upgraded = true;
                        }
                    }
                    if (!valid_trophy_context(remote_context)) {
                        fail({ .message = fmt::format("Downloaded Trophy progress for {} has invalid metadata.", id) });
                        return;
                    }
                }

                const auto local_trophy_sync = local_exists
                    ? make_trophy_sync(local_context, 0)
                    : TrophySync{};
                const auto remote_trophy_sync = make_trophy_sync(remote_context, 0);
                const bool local_unlocks_need_upload = local_exists
                    && has_unlocked_trophies_missing_from(local_trophy_sync, remote_trophy_sync);
                const bool keep_local_metadata = local_exists
                    && local_trophy_context_is_more_complete(local_context, remote_context);
                if (keep_local_metadata) {
                    if (!merge_unlocked_trophies(local_context, remote_context)) {
                        fail({ .message = fmt::format(
                                   "The selected Trophy set for {} cannot represent every unlocked Trophy.", id) });
                        return;
                    }
                    if (!local_context.save_trophy_progress_file()) {
                        fail({ .message = fmt::format("Could not save merged Trophy progress for {}.", id) });
                        return;
                    }
                    remote_context = std::move(local_context);
                } else {
                    if (local_exists && !merge_unlocked_trophies(remote_context, local_context)) {
                        fail({ .message = fmt::format(
                                   "The selected Trophy set for {} cannot represent every unlocked Trophy.", id) });
                        return;
                    }
                    if (zipped_archive) {
                        if (!install_downloaded_trophy_archive(
                                emuenv, id, staged_directory, remote_context, decode_error)) {
                            fail({ .message = decode_error });
                            return;
                        }
                    } else if (!remote_context.save_trophy_progress_file()) {
                        fail({ .message = fmt::format("Could not save downloaded Trophy progress for {}.", id) });
                        return;
                    }
                }

                const auto remote = remote_progress.find(id);
                const auto local = local_progress.find(id);
                const time_t last_updated = std::max(
                    remote == remote_progress.end() ? time_t{} : remote->second.last_updated,
                    local == local_progress.end() ? time_t{} : local->second.last_updated);
                const auto title_file = target_directory / "TRPTITLE.DAT";
                if (last_updated > 0) {
                    std::error_code timestamp_error;
                    fs::last_write_time(title_file, fs_utils::to_file_time(last_updated), timestamp_error);
                    if (timestamp_error)
                        LOG_WARN("Could not preserve downloaded Trophy timestamp for {}: {}", id, timestamp_error.message());
                }
                local_progress[id] = make_trophy_sync(remote_context, last_updated);
                if ((local_unlocks_need_upload || legacy_progress_upgraded)
                    && std::find(to_upload.begin(), to_upload.end(), id) == to_upload.end()) {
                    to_upload.push_back(id);
                    ++total_operations;
                }
                sync_downloaded.push_back(id);
                ++completed_operations;
                update_progress();
            }

            for (size_t upload_index = 0; upload_index < to_upload.size(); ++upload_index) {
                if (sync_cancel || !account_matches())
                    break;
                const auto &id = to_upload[upload_index];
                np::trophy::Context context{};
                fs::path upload_path;
                if (!read_trophy_progress_context(emuenv, id, context, upload_path)) {
                    fail({ .message = fmt::format("Could not load Trophy progress for upload: {}.", id) });
                    return;
                }

                const auto title_data_path = np::trophy::detail::trophy_title_data_directory(
                    emuenv.vita_fs_path, user_id, id);
                std::vector<uint8_t> transaction_bytes;
                uint64_t transaction_sequence = 0;
                std::string pfs_error;
                const auto archive_path = emuenv.cache_path / fmt::format("{}.psvimg", id);
                TemporaryPathCleanup archive_cleanup{};
                std::string archive_error_message;
                if (!fs::is_regular_file(upload_path)) {
                    fail({ .message = fmt::format("Local Trophy archive for {} is missing TRPTITLE.DAT.", id) });
                    return;
                }
                {
                    std::lock_guard progress_lock(emuenv.io.trophy_progress_mutex);
                    if (!load_trophy_pfs_files(
                            emuenv, id, title_data_path, nullptr, transaction_bytes, pfs_error)) {
                        archive_error_message = pfs_error;
                    } else if (!np::trophy::validate_transaction_progress_file(
                                   transaction_bytes, id, &transaction_sequence)) {
                        archive_error_message = fmt::format("Local TRPTRANS.DAT for {} is invalid.", id);
                    } else {
                        std::error_code archive_error;
                        if (fs::exists(archive_path, archive_error) || archive_error) {
                            archive_error_message = archive_error
                                ? fmt::format("Could not inspect temporary Trophy archive for {}: {}", id, archive_error.message())
                                : fmt::format("A previous temporary Trophy archive exists for {}. Move or remove it before retrying.", id);
                        } else {
                            archive_cleanup.path = archive_path;
                            if (!create_zip_from_directory(title_data_path, archive_path))
                                archive_error_message = fmt::format("Could not create Trophy archive for {}.", id);
                        }
                    }
                }
                if (!archive_error_message.empty()) {
                    fail({ .message = archive_error_message });
                    return;
                }

                const auto local_info = make_trophy_sync(context, local_progress.at(id).last_updated);
                local_progress[id] = local_info;
                trophies = document.child("trophies");
                if (!trophies)
                    trophies = document.append_child("trophies");
                auto np_node = trophies.find_child_by_attribute("np", "commid", id.c_str());
                if (!np_node) {
                    np_node = trophies.append_child("np");
                    np_node.append_attribute("commid").set_value(id.c_str());
                }
                auto updated = np_node.attribute("last_updated");
                if (!updated)
                    updated = np_node.append_attribute("last_updated");
                updated.set_value(static_cast<unsigned long long>(local_info.last_updated));
                for (auto existing_np : trophies.children("np"))
                    existing_np.remove_attribute("archive_version");
                auto progress = np_node.child("progress");
                if (!progress)
                    progress = np_node.append_child("progress");
                progress.remove_attribute("total_count");
                const auto set_count = [&progress](const char *name, uint64_t value) {
                    auto attribute = progress.attribute(name);
                    if (!attribute)
                        attribute = progress.append_attribute(name);
                    attribute.set_value(value);
                };
                set_count("unlocked_count", local_info.unlocked_ids.size());
                set_count("platinum", local_info.platinum);
                set_count("gold", local_info.gold);
                set_count("silver", local_info.silver);
                set_count("bronze", local_info.bronze);
                set_count("percent", local_info.progress);
                auto unlocked = np_node.child("unlocked");
                if (!unlocked)
                    unlocked = np_node.append_child("unlocked");
                unlocked.remove_children();
                for (const auto &trophy_id : local_info.unlocked_ids) {
                    unlocked.append_child("trophy").append_attribute("id").set_value(trophy_id.c_str());
                }
                np_node.remove_child("groups");
                if (upload_index + 1 == to_upload.size() && (!automatic_sync || has_full_local_progress)) {
                    auto version = trophies.attribute("version");
                    if (!version)
                        version = trophies.append_attribute("version");
                    version.set_value(kTrophySyncXmlVersion);
                }

                std::stringstream metadata;
                document.save(metadata);
                const auto url = get_v3kn_server_url(user_info.host,
                    fmt::format("v3kn/upload_file?type=trophy&id={}", id));
                const auto response = net_utils::upload_file(url, fs_utils::path_to_utf8(archive_path),
                    user_info.token, metadata.str());
                handle_v3kn_status(emuenv, response, &user_info);
                if (!response.is_success() || !response.body.starts_with("OK:")) {
                    fail(get_v3kn_error(response));
                    return;
                }
                ++completed_operations;
                update_progress();
            }
            if (!sync_cancel.load() && account_matches()) {
                std::lock_guard state_lock(trophy_sync_state_mutex);
                if (trophy_sync_request_generation.load() == request_generation) {
                    TrophySyncState completed_state;
                    std::string state_error;
                    if (!load_trophy_sync_state(emuenv, completed_state, state_error)) {
                        if (!state_error.empty()) {
                            fail({ .message = state_error });
                            return;
                        }
                        completed_state = {};
                    }
                    completed_state.last_sync = std::time(nullptr);
                    if (automatic_sync) {
                        for (const auto &id : sync_state.pending_ids)
                            completed_state.pending_ids.erase(id);
                    } else {
                        completed_state.pending_ids.clear();
                    }
                    if (!save_trophy_sync_state(emuenv, completed_state, state_error)) {
                        fail({ .message = state_error });
                        return;
                    }
                }
            }
            sync_progress = 1.f;
        } catch (const fs::filesystem_error &error) {
            fail({ .message = fmt::format("Trophy synchronization filesystem error: {}", error.what()) });
        }
    }).detach();
}

void start_trophy_sync(EmuEnvState &emuenv, std::map<std::string, TrophySync> trophy_progress,
    std::atomic<float> &sync_progress, std::atomic<bool> &sync_cancel,
    std::vector<std::string> &sync_downloaded, TrophySyncErrorCallback on_error) {
    TrophySyncState sync_state;
    std::string state_error;
    {
        std::lock_guard state_lock(trophy_sync_state_mutex);
        if (!load_trophy_sync_state(emuenv, sync_state, state_error)) {
            if (!state_error.empty()) {
                if (on_error)
                    on_error({ .message = state_error });
                else
                    LOG_ERROR("V3KN trophy sync: {}", state_error);
                return;
            }
            sync_state = {};
        }
    }
    start_trophy_sync_internal(emuenv, std::move(trophy_progress), sync_progress, sync_cancel,
        sync_downloaded, std::move(on_error), std::move(sync_state), false);
}

void start_trophy_auto_sync(EmuEnvState &emuenv, TrophySyncErrorCallback on_error) {
    if (!is_v3kn_logged_in())
        return;
    TrophySyncState sync_state;
    std::map<std::string, TrophySync> local_progress;
    std::string state_error;
    {
        std::lock_guard state_lock(trophy_sync_state_mutex);
        if (!load_trophy_sync_state(emuenv, sync_state, state_error)) {
            if (!state_error.empty()) {
                LOG_ERROR("V3KN trophy sync: {}", state_error);
                if (on_error)
                    on_error({ .message = state_error });
                return;
            }
            std::string scan_error;
            if (!collect_local_trophy_progress(emuenv, local_progress, scan_error)) {
                LOG_ERROR("V3KN trophy sync scan failed: {}", scan_error);
                if (on_error)
                    on_error({ .message = scan_error });
                return;
            }
            for (const auto &[id, _] : local_progress)
                sync_state.pending_ids.insert(id);
        }
    }
    if (sync_state.pending_ids.empty())
        return;
    static std::atomic<float> progress{ 0.f };
    static std::atomic<bool> cancel{ false };
    static std::vector<std::string> downloaded;
    start_trophy_sync_internal(emuenv, std::move(local_progress), progress, cancel, downloaded, std::move(on_error),
        std::move(sync_state), true);
}

void add_pending_trophy_sync(EmuEnvState &emuenv, const std::string &np_com_id) {
    if (!valid_trophy_id(np_com_id)) {
        LOG_ERROR("Cannot queue invalid NPComm ID for Trophy sync: {}", np_com_id);
        return;
    }

    std::lock_guard state_lock(trophy_sync_state_mutex);
    TrophySyncState sync_state;
    std::string state_error;
    bool reset_state = false;
    if (!load_trophy_sync_state(emuenv, sync_state, state_error)) {
        if (!state_error.empty()) {
            LOG_ERROR("V3KN trophy sync: {}", state_error);
            return;
        }
        reset_state = true;
        std::map<std::string, TrophySync> local_progress;
        std::string scan_error;
        if (!collect_local_trophy_progress(emuenv, local_progress, scan_error)) {
            LOG_ERROR("V3KN trophy sync scan failed: {}", scan_error);
            return;
        }
        for (const auto &[id, _] : local_progress)
            sync_state.pending_ids.insert(id);
    }
    const bool inserted = sync_state.pending_ids.insert(np_com_id).second;
    if ((reset_state || inserted) && !save_trophy_sync_state(emuenv, sync_state, state_error)) {
        LOG_ERROR("V3KN trophy sync: {}", state_error);
        return;
    }
    trophy_sync_request_generation.fetch_add(1);
}

// Online Storage
bool get_savedata_info(EmuEnvState &emuenv, const std::string &titleid, Error &error) {
    error = {};
    std::map<SaveDataType, SaveDataInfo> savedata_info;

    // Get local savedata info
    const fs::path save_data_path = { emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "savedata" / titleid };
    if (fs::exists(save_data_path) && !fs::is_empty(save_data_path)) {
        auto &save_data_info_local = savedata_info[SAVE_DATA_TYPE_LOCAL];
        uint64_t total_size_local = 0;
        time_t global_last_updated = 0;
        for (auto &file : fs::recursive_directory_iterator(save_data_path)) {
            if (!file.is_regular_file())
                continue;

            const auto file_size = fs::file_size(file.path());
            const auto last_updated = fs_utils::to_time_t(fs::last_write_time(file.path()));
            SaveEntry entry{
                .rel_path = fs::relative(file.path(), save_data_path).generic_string(),
                .last_updated = last_updated
            };
            save_data_info_local.files.push_back(entry);
            global_last_updated = std::max(global_last_updated, last_updated);
            total_size_local += file_size;
        }
        save_data_info_local.last_updated = global_last_updated;
        save_data_info_local.total_size = total_size_local;
    }
    {
        std::lock_guard lock(emuenv.v3kn.storage_state.savedata_info_mutex);
        emuenv.v3kn.storage_state.savedata_info = savedata_info;
    }

    const auto user_info = get_v3kn_user_info(emuenv);
    const std::string url = get_v3kn_server_url(user_info.host, fmt::format("v3kn/save_info?titleid={}", titleid));
    const auto response = net_utils::get_web_response_ex(url, user_info.token);

    // Handle response and update connection status
    handle_v3kn_status(emuenv, response, &user_info);

    if (!response.is_success()) {
        error = get_v3kn_error(response);
        return false;
    }

    if (response.body.starts_with("WARN:")) {
        LOG_WARN("V3KN get savedata info: server warning: {}", response.body);
        return true;
    } else if (response.body.starts_with("ERR:")) {
        error = get_v3kn_error(response);
        return false;
    }

    pugi::xml_document doc;
    pugi::xml_parse_result result = doc.load_string(response.body.c_str());
    if (!result) {
        LOG_WARN("V3KN get savedata info: failed to parse XML: {}", result.description());
        return false;
    }

    pugi::xml_node savedata_node = doc.child("savedata");
    if (!savedata_node) {
        LOG_WARN("V3KN get savedata info: missing <savedata> node");
        return false;
    }

    auto &save_data_info_cloud = savedata_info[SAVE_DATA_TYPE_CLOUD];
    save_data_info_cloud.last_updated = static_cast<time_t>(savedata_node.attribute("last_updated").as_ullong());
    save_data_info_cloud.last_uploaded = static_cast<time_t>(savedata_node.attribute("last_uploaded").as_ullong());
    save_data_info_cloud.total_size = savedata_node.attribute("total_size").as_ullong();
    for (pugi::xml_node file_node : savedata_node.children("file")) {
        SaveEntry entry{
            .rel_path = file_node.attribute("path").as_string(),
            .last_updated = static_cast<time_t>(file_node.attribute("last_updated").as_ullong())
        };
        save_data_info_cloud.files.push_back(entry);
    }
    {
        std::lock_guard lock(emuenv.v3kn.storage_state.savedata_info_mutex);
        emuenv.v3kn.storage_state.savedata_info = std::move(savedata_info);
    }

    return true;
}

void download_savedata(EmuEnvState &emuenv, const std::string &titleid, std::function<void(const Error &)> on_error) {
    const fs::path savedata_path = emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "savedata" / titleid;
    const fs::path savedata_cache_path = emuenv.cache_path / fmt::format("{}.psvimg", titleid);

    const auto savedata_info_cloud = [&] {
        std::lock_guard lock(emuenv.v3kn.storage_state.savedata_info_mutex);
        return emuenv.v3kn.storage_state.savedata_info[SAVE_DATA_TYPE_CLOUD];
    }();

    reset_progress(emuenv.v3kn.storage_state);

    const auto user_info = get_v3kn_user_info(emuenv);
    std::thread([&emuenv, titleid, savedata_path, savedata_cache_path, savedata_info_cloud, user_info, on_error = std::move(on_error)]() {
        auto &storage_state = emuenv.v3kn.storage_state;
        auto finish = [&storage_state] {
            if (storage_state.progress.load() >= 100.f) {
                // Wait for progress to reach 100% and display please wait dialog a minimum time before proceeding for a better UX
                {
                    std::unique_lock<std::mutex> lck(storage_state.mutex_progress);
                    storage_state.cv_progress.wait(lck, [&] {
                        return storage_state.please_wait_done.load();
                    });
                }
            }
            storage_state.operation_finished.store(true);
        };
        auto fail = [&finish, &on_error](const Error &error) {
            LOG_ERROR("V3KN storage: {}", error.message);
            if (on_error)
                on_error(error);
            finish();
        };

        auto progress_callback = [&storage_state](float updated_progress, uint64_t updated_remaining, uint64_t updated_bytes_done) {
            storage_state.progress = updated_progress;
            storage_state.bytes_done = updated_bytes_done;
            storage_state.remaining = updated_remaining;
            return &storage_state.progress_state;
        };

        const std::string url = get_v3kn_server_url(user_info.host, fmt::format("v3kn/download_file?type=savedata&id={}", titleid));

        try {
            if (fs::exists(savedata_cache_path))
                fs::remove(savedata_cache_path);

            const auto savedata_cache_str = fs_utils::path_to_utf8(savedata_cache_path);
            const auto res = net_utils::download_file_ex(url, savedata_cache_str, progress_callback, user_info.token);

            // Handle response and update connection status
            handle_v3kn_status(emuenv, res, &user_info);

            if (!res.is_success() || res.body.starts_with("ERR:")) {
                fail(get_v3kn_error(res));
                LOG_ERROR("Failed to download {}", savedata_cache_str);
                return;
            }

            // Verify downloaded file size
            const auto file_size = fs::file_size(savedata_cache_path);
            if ((file_size == 0) || (file_size != savedata_info_cloud.total_size)) {
                fs::remove(savedata_cache_path);
                fail({ .message = "Downloaded savedata size mismatch, please try again." });
                LOG_ERROR("Downloaded savedata size mismatch: expected {}, got {}", savedata_info_cloud.total_size, file_size);
                return;
            }

            // Extract savedata zip in a temp folder first to avoid partial overwrite if extraction fails
            const auto save_data_temp_path = fs::path{ savedata_path.parent_path() / (titleid + "_v3kn") };
            if (fs::exists(save_data_temp_path))
                fs::remove_all(save_data_temp_path);
            const auto ret = extract_zip_to_directory(savedata_cache_path, save_data_temp_path);
            fs::remove(savedata_cache_path);
            if (!ret) {
                fs::remove_all(save_data_temp_path);
                fail({ .message = "Failed to extract savedata zip, please try again." });
                return;
            }

            // Validate all files and timestamps before replacing the local save.
            uint64_t total_size_local = 0;
            for (const auto &entry : savedata_info_cloud.files) {
                std::string filename = entry.rel_path;
                std::replace(filename.begin(), filename.end(), '\\', '/');
                const auto entry_path = fs_utils::utf8_to_path(filename);
                const auto local_file_path = (save_data_temp_path / entry_path).lexically_normal();
                const auto relative_path = local_file_path.lexically_relative(save_data_temp_path.lexically_normal());
                if (filename.find(':') != std::string::npos || entry_path.has_root_path() || relative_path.empty()
                    || relative_path.has_root_path() || *relative_path.begin() == ".." || relative_path == ".") {
                    fail({ .message = "Invalid savedata file path in cloud metadata." });
                    return;
                }
                total_size_local += fs::file_size(local_file_path);
                fs::last_write_time(local_file_path, fs_utils::to_file_time(entry.last_updated));
            }
            fs::last_write_time(save_data_temp_path, fs_utils::to_file_time(savedata_info_cloud.last_updated));

            // Keep the original save until the replacement has been installed successfully.
            const auto backup_path = savedata_path.parent_path() / (titleid + "_v3kn_backup");
            if (fs::exists(backup_path)) {
                fail({ .message = fmt::format("A savedata recovery backup already exists at {}. Restore or move it before retrying.", fs_utils::path_to_utf8(backup_path)) });
                return;
            }
            const bool had_local_save = fs::exists(savedata_path);
            if (had_local_save)
                fs::rename(savedata_path, backup_path);

            // Rename temp folder to actual savedata folder
            std::error_code replace_error;
            fs::rename(save_data_temp_path, savedata_path, replace_error);
            if (replace_error) {
                if (had_local_save) {
                    std::error_code restore_error;
                    fs::rename(backup_path, savedata_path, restore_error);
                    if (restore_error) {
                        fail({ .message = fmt::format("Failed to replace savedata: {}. Restoring the original also failed: {}. The original save is preserved at {}.", replace_error.message(), restore_error.message(), fs_utils::path_to_utf8(backup_path)) });
                        return;
                    }
                }
                fail({ .message = fmt::format("Failed to replace savedata: {}. The original save has not been changed.", replace_error.message()) });
                return;
            }

            auto savedata_info_local = savedata_info_cloud;
            savedata_info_local.total_size = total_size_local;
            {
                std::lock_guard lock(storage_state.savedata_info_mutex);
                storage_state.savedata_info[SAVE_DATA_TYPE_LOCAL] = std::move(savedata_info_local);
            }

            // Remove existing savedata if extracted successfully
            if (had_local_save)
                fs::remove_all(backup_path);
        } catch (const fs::filesystem_error &error) {
            fail({ .message = fmt::format("Savedata download filesystem error: {}", error.what()) });
            return;
        }
        finish();
        LOG_INFO("Download successful for titleid {}", titleid);
    }).detach();
}

void upload_savedata(EmuEnvState &emuenv, const std::string &titleid, std::function<void(const Error &)> on_error) {
    const fs::path savedata_path = { emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "savedata" / titleid };
    if (!fs::exists(savedata_path) || fs::is_empty(savedata_path)) {
        LOG_WARN("No savedata to upload for titleid {}", titleid);
        return;
    }

    const fs::path savedata_cache_path{ emuenv.cache_path / fmt::format("{}.psvimg", titleid) };

    reset_progress(emuenv.v3kn.storage_state);

    const auto user_info = get_v3kn_user_info(emuenv);
    std::thread([&emuenv, titleid, savedata_path, savedata_cache_path, user_info, on_error = std::move(on_error)]() {
        auto &storage_state = emuenv.v3kn.storage_state;
        auto finish = [&storage_state] {
            if (storage_state.progress.load() >= 100.f) {
                // Wait for progress to reach 100% and display please wait dialog a minimum time before proceeding for a better UX
                {
                    std::unique_lock<std::mutex> lck(storage_state.mutex_progress);
                    storage_state.cv_progress.wait(lck, [&] {
                        return storage_state.please_wait_done.load();
                    });
                }
            }
            storage_state.operation_finished.store(true);
        };
        auto fail = [&finish, &on_error](const Error &error) {
            LOG_ERROR("V3KN storage: {}", error.message);
            if (on_error)
                on_error(error);
            finish();
        };

        auto progress_callback = [&storage_state](float updated_progress, uint64_t updated_remaining, uint64_t updated_bytes_done) {
            storage_state.progress = updated_progress;
            storage_state.bytes_done = updated_bytes_done;
            storage_state.remaining = updated_remaining;
            return &storage_state.progress_state;
        };

        auto savedata_info_local = [&] {
            std::lock_guard lock(storage_state.savedata_info_mutex);
            return storage_state.savedata_info[SAVE_DATA_TYPE_LOCAL];
        }();

        try {
            if (!create_zip_from_directory(savedata_path, savedata_cache_path)) {
                LOG_ERROR("Failed to create savedata zip");
                fail({ .message = "Failed to create savedata zip." });
                return;
            }

            const auto total_size = fs::file_size(savedata_cache_path);
            const auto last_uploaded = std::time(0);

            std::stringstream savedata_info_xml;
            pugi::xml_document doc;
            pugi::xml_node savedata_node = doc.append_child("savedata");
            for (const auto &entry : savedata_info_local.files) {
                auto file_node = savedata_node.append_child("file");
                file_node.append_attribute("path").set_value(entry.rel_path.c_str());
                file_node.append_attribute("last_updated").set_value(static_cast<unsigned long long>(entry.last_updated));
            }
            savedata_node.append_attribute("last_uploaded").set_value(static_cast<unsigned long long>(last_uploaded));
            savedata_node.append_attribute("last_updated").set_value(static_cast<unsigned long long>(savedata_info_local.last_updated));
            savedata_node.append_attribute("total_size").set_value(total_size);
            doc.save(savedata_info_xml);

            const std::string url = get_v3kn_server_url(user_info.host, fmt::format("v3kn/upload_file?type=savedata&id={}", titleid));

            const std::string filepath_str = fs_utils::path_to_utf8(savedata_cache_path);
            const auto res = net_utils::upload_file(url, filepath_str, user_info.token, savedata_info_xml.str(), progress_callback);
            // Handle response and update connection status
            handle_v3kn_status(emuenv, res, &user_info);

            fs::remove(savedata_cache_path);

            if (!res.is_success() || !res.body.starts_with("OK:")) {
                fail(get_v3kn_error(res));
                LOG_ERROR("Upload failed for {}", filepath_str);
                return;
            }

            std::smatch match;
            // Expected format: "OK:quota_used:quota_total"
            std::regex regex_pattern(R"(OK:(\d+):(\d+))");
            if (std::regex_search(res.body, match, regex_pattern) && match.size() == 3) {
                // Update user info of quota
                {
                    auto &account_state = emuenv.v3kn.account_state;
                    std::lock_guard lock(account_state.user_info_mutex);
                    if (account_state.user_info.host == user_info.host && account_state.user_info.token == user_info.token) {
                        account_state.user_info.quota_used = std::strtoull(match[1].str().c_str(), nullptr, 10);
                        account_state.user_info.quota_total = std::strtoull(match[2].str().c_str(), nullptr, 10);
                    }
                }

                // Update cloud savedata info
                savedata_info_local.last_uploaded = last_uploaded;
                auto savedata_info_cloud = savedata_info_local;
                savedata_info_cloud.total_size = total_size;
                {
                    std::lock_guard lock(storage_state.savedata_info_mutex);
                    storage_state.savedata_info[SAVE_DATA_TYPE_LOCAL] = std::move(savedata_info_local);
                    storage_state.savedata_info[SAVE_DATA_TYPE_CLOUD] = std::move(savedata_info_cloud);
                }
                LOG_INFO("Upload successful for titleid {}", titleid);
            } else
                LOG_WARN("Unexpected upload response format: {}", res.body);
        } catch (const fs::filesystem_error &error) {
            std::error_code cleanup_error;
            fs::remove(savedata_cache_path, cleanup_error);
            if (cleanup_error)
                LOG_WARN("Failed to remove temporary savedata archive {}: {}", fs_utils::path_to_utf8(savedata_cache_path), cleanup_error.message());
            fail({ .message = fmt::format("Savedata upload filesystem error: {}", error.what()) });
            return;
        }

        finish();
    }).detach();
}

void sync_game_stitle(EmuEnvState &emuenv, std::string title_id, const SfoFile &sfo_file) {
    SfoFile sfo_copy = sfo_file;
    std::thread([&emuenv, title_id = std::move(title_id), sfo_file = std::move(sfo_copy)]() mutable {
        if (!wait_for_v3kn_login(5000)) {
            LOG_WARN("V3KN not logged in after waiting, skipping short title info sync");
            return;
        }

        const auto user_info = get_v3kn_user_info(emuenv);
        if (user_info.online_id.empty() || user_info.token.empty()) {
            LOG_WARN("V3KN login has no account credentials, skipping short title info sync for {}", title_id);
            return;
        }

        const auto check_url = get_v3kn_server_url(user_info.host, fmt::format("v3kn/check_stitle_info?titleid={}", title_id));
        const auto check_response = net_utils::get_web_response_ex(check_url, user_info.token);
        handle_v3kn_status(emuenv, check_response, &user_info);
        if (!check_response.is_success() || check_response.body.starts_with("ERR:")) {
            LOG_WARN("V3KN short title info check failed for {}: {}", title_id, get_v3kn_error(check_response).message);
            return;
        }
        if (check_response.body.starts_with("OK:")) {
            LOG_INFO("Short title info for {} already exists on V3KN; skipping SFO upload", title_id);
            return;
        }

        nlohmann::json payload;
        payload["titleid"] = title_id;
        nlohmann::json names;
        const auto sanitize_short_title = [](std::string &title) {
            std::replace(title.begin(), title.end(), '\n', ' ');
            std::replace(title.begin(), title.end(), '\r', ' ');
            boost::trim(title);
        };

        std::string default_title;
        if (sfo::get_data_by_key(default_title, sfo_file, "STITLE")) {
            sanitize_short_title(default_title);
            names["default"] = default_title;
        }
        for (int i = 0; i < 20; ++i) {
            std::string title;
            const auto key = fmt::format("STITLE_{:02}", i);
            if (sfo::get_data_by_key(title, sfo_file, key)) {
                sanitize_short_title(title);
                names[fmt::format("{:02}", i)] = title;
            }
        }
        payload["names"] = std::move(names);

        const auto upload_url = get_v3kn_server_url(user_info.host, "v3kn/upload_stitle_info");
        const auto upload_response = net_utils::get_web_response_ex(upload_url, user_info.token, payload.dump());
        handle_v3kn_status(emuenv, upload_response, &user_info);
        if (!upload_response.is_success() || upload_response.body.starts_with("ERR:")) {
            LOG_WARN("V3KN short title info upload failed for {}: {}", title_id, get_v3kn_error(upload_response).message);
            return;
        }
        LOG_INFO("Short title info sync completed on V3KN for {}", title_id);
    }).detach();
}

} // namespace v3kn

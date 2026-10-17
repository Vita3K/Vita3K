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

#include <emuenv/state.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/state.h>

#include <np/trophy/collection.h>
#include <np/trophy/trophy_mount.h>

#include <packages/sfo.h>

#include <boost/algorithm/string/trim.hpp>

#include <util/fs.h>
#include <util/log.h>
#include <util/net_utils.h>

#include <miniz.h>
#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <iterator>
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
    const std::string &np_com_id, TrophyProgressInfo &trophy_progress_info) {
    if (np_com_id.size() != 12 || np_com_id[9] != '_'
        || !std::isdigit(static_cast<unsigned char>(np_com_id[10]))
        || !std::isdigit(static_cast<unsigned char>(np_com_id[11]))) {
        LOG_ERROR("Invalid Trophy communication ID: {}", np_com_id);
        return false;
    }

    std::vector<uint8_t> bytes;
    bool legacy_format = false;
    fs::path modified_path;
    const auto status = np::trophy::load_collection_progress_file(emuenv.io, emuenv.vita_fs_path,
        emuenv.io.user_id, np_com_id, bytes, legacy_format, &modified_path);
    if (status != np::trophy::CollectionProgressStatus::Found)
        return false;

    context = np::trophy::Context{};
    context.io = &emuenv.io;
    context.vita_fs_path = emuenv.vita_fs_path;
    context.trophy_progress_output_file_path = "trophy_dat0:/";
    std::copy_n(np_com_id.begin(), 9, context.comm_id.data);
    context.comm_id.term = '_';
    context.comm_id.num = static_cast<uint8_t>((np_com_id[10] - '0') * 10 + np_com_id[11] - '0');

    const bool loaded = legacy_format
        ? context.load_legacy_trophy_progress_file(bytes)
        : context.load_trophy_progress_file(bytes);
    if (!loaded) {
        LOG_ERROR("Failed to decode {} Trophy progress data for {}",
            legacy_format ? "legacy" : "native", np_com_id);
        return false;
    }
    if (!valid_trophy_context(context)) {
        LOG_ERROR("Invalid Trophy progress metadata for {} (trophies={}, groups={})",
            np_com_id, context.trophy_count, context.group_count);
        return false;
    }

    trophy_progress_info = {};
    trophy_progress_info.last_updated = fs_utils::to_time_t(fs::last_write_time(modified_path));
    uint32_t trophy_index = 0;
    for (uint32_t group = 0; group < context.trophy_count_by_group.size(); ++group) {
        const auto group_count = context.trophy_count_by_group[group];
        const auto group_id = fmt::format("{:03}", group);
        for (uint32_t i = 0; i < group_count && trophy_index < context.trophy_count; ++i, ++trophy_index) {
            if (!context.is_trophy_unlocked(trophy_index))
                continue;
            const auto trophy_id = fmt::format("{:03}", trophy_index);
            const auto grade = context.trophy_kinds[trophy_index];
            ++trophy_progress_info.unlocked_type_count[group_id][grade];
            trophy_progress_info.unlocked_ids[group_id].push_back(trophy_id);
        }
        if (group_count != 0) {
            const std::optional<int32_t> progress_group = context.group_count == 0
                ? std::nullopt
                : std::optional<int32_t>(static_cast<int32_t>(group));
            trophy_progress_info.progress[group_id] = context.get_progress_percentage(progress_group);
        }
    }
    for (uint32_t trophy_index = 0; trophy_index < context.trophy_count; ++trophy_index) {
        if (!context.is_trophy_unlocked(trophy_index))
            continue;
        const auto trophy_id = fmt::format("{:03}", trophy_index);
        const auto grade = context.trophy_kinds[trophy_index];
        ++trophy_progress_info.unlocked_type_count["global"][grade];
        trophy_progress_info.unlocked_ids["global"].push_back(trophy_id);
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

namespace {

std::atomic_bool trophy_sync_running{ false };

bool valid_trophy_id(const std::string &id) {
    return id.size() == 12 && id[9] == '_'
        && std::all_of(id.begin(), id.end(), [](unsigned char character) {
               return std::isalnum(character) || character == '_' || character == '-';
           })
        && std::isdigit(static_cast<unsigned char>(id[10])) && std::isdigit(static_cast<unsigned char>(id[11]));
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

std::map<std::string, TrophySync> collect_local_trophy_progress(EmuEnvState &emuenv) {
    std::map<std::string, TrophySync> progress;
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
            np::trophy::Context context{};
            TrophyProgressInfo stats{};
            if (load_and_compute_trophy_stats(emuenv, context, id, stats))
                progress.emplace(id, make_trophy_sync(stats));
        }
    }
    return progress;
}

bool read_trophy_progress_bytes(EmuEnvState &emuenv, const std::string &id,
    std::vector<uint8_t> &bytes, np::trophy::Context &context, fs::path &modified_path, bool &legacy_format) {
    legacy_format = false;
    if (np::trophy::load_collection_progress_file(emuenv.io, emuenv.vita_fs_path,
            emuenv.io.user_id, id, bytes, legacy_format, &modified_path)
        != np::trophy::CollectionProgressStatus::Found)
        return false;

    context = np::trophy::Context{};
    context.io = &emuenv.io;
    context.vita_fs_path = emuenv.vita_fs_path;
    context.trophy_progress_output_file_path = "trophy_dat0:/";
    std::copy_n(id.begin(), 9, context.comm_id.data);
    context.comm_id.term = '_';
    context.comm_id.num = static_cast<uint8_t>((id[10] - '0') * 10 + id[11] - '0');
    const bool loaded = legacy_format
        ? context.load_legacy_trophy_progress_file(bytes)
        : context.load_trophy_progress_file(bytes);
    return loaded && valid_trophy_context(context);
}

void start_trophy_sync_internal(EmuEnvState &emuenv, std::map<std::string, TrophySync> trophy_progress,
    std::atomic<float> &sync_progress, std::atomic<bool> &sync_cancel,
    std::vector<std::string> &sync_downloaded, v3kn::TrophySyncErrorCallback on_error) {
    std::map<std::string, TrophySync> local_progress;
    try {
        local_progress = collect_local_trophy_progress(emuenv);
    } catch (const fs::filesystem_error &error) {
        if (on_error)
            on_error({ .message = fmt::format("Could not scan local Trophy progress: {}", error.what()) });
        sync_progress = 1.f;
        return;
    }
    for (auto &[id, info] : trophy_progress)
        if (valid_trophy_id(id))
            local_progress.try_emplace(id, std::move(info));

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
                    &sync_downloaded, on_error = std::move(on_error)]() mutable {
        struct RunningGuard {
            ~RunningGuard() { trophy_sync_running.store(false); }
        } running_guard;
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
            if (trophies) {
                for (const auto &node : trophies.children("np")) {
                    const std::string id = node.attribute("commid").as_string();
                    if (!valid_trophy_id(id))
                        continue;
                    TrophySync remote{};
                    remote.last_updated = static_cast<time_t>(node.attribute("last_updated").as_ullong());
                    const auto progress = node.child("progress");
                    remote.progress = progress.attribute("percent").as_uint();
                    remote.platinum = progress.attribute("platinum").as_uint();
                    remote.gold = progress.attribute("gold").as_uint();
                    remote.silver = progress.attribute("silver").as_uint();
                    remote.bronze = progress.attribute("bronze").as_uint();
                    for (const auto &unlocked : node.child("unlocked").children("trophy"))
                        remote.unlocked_ids.push_back(unlocked.attribute("id").as_string());
                    remote_progress.emplace(id, std::move(remote));
                }
            }

            std::vector<std::string> to_upload;
            std::vector<std::string> to_download;
            for (const auto &[id, local] : local_progress) {
                const auto remote = remote_progress.find(id);
                if (remote == remote_progress.end() || local.progress > remote->second.progress || incomplete)
                    to_upload.push_back(id);
                else if (remote->second.progress > local.progress)
                    to_download.push_back(id);
            }
            for (const auto &[id, remote] : remote_progress)
                if (!local_progress.contains(id) && remote.progress > 0)
                    to_download.push_back(id);

            const size_t total_operations = to_upload.size() + to_download.size();
            size_t completed_operations = 0;
            const auto update_progress = [&] {
                sync_progress = total_operations == 0 ? 1.f
                                                      : static_cast<float>(completed_operations) / static_cast<float>(total_operations);
            };
            for (const auto &id : to_download) {
                if (sync_cancel || !account_matches())
                    break;
                const auto temp_path = emuenv.cache_path / fmt::format("{}.trophy-sync", id);
                const auto url = get_v3kn_server_url(user_info.host,
                    fmt::format("v3kn/download_file?type=trophy&id={}", id));
                const auto response = net_utils::download_file_ex(url, fs_utils::path_to_utf8(temp_path), {}, user_info.token);
                handle_v3kn_status(emuenv, response, &user_info);
                if (!response.is_success() || response.body.starts_with("ERR:")) {
                    fail(get_v3kn_error(response));
                    return;
                }

                std::ifstream input(temp_path, std::ios::binary);
                if (!input.is_open()) {
                    fail({ .message = fmt::format("Could not read downloaded trophy progress for {}.", id) });
                    return;
                }
                std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                const bool read_failed = input.bad();
                input.close();
                std::error_code remove_error;
                fs::remove(temp_path, remove_error);
                if (read_failed || bytes.empty()) {
                    fail({ .message = fmt::format("Downloaded trophy progress for {} is empty or unreadable.", id) });
                    return;
                }
                np::trophy::Context context{};
                context.io = &emuenv.io;
                context.vita_fs_path = emuenv.vita_fs_path;
                context.trophy_progress_output_file_path = "trophy_dat0:/";
                std::copy_n(id.begin(), 9, context.comm_id.data);
                context.comm_id.term = '_';
                context.comm_id.num = static_cast<uint8_t>((id[10] - '0') * 10 + id[11] - '0');
                const bool native_progress = context.load_trophy_progress_file(bytes);
                const bool legacy_progress = !native_progress && context.load_legacy_trophy_progress_file(bytes);
                const bool valid = (native_progress || legacy_progress) && valid_trophy_context(context);
                if (!valid) {
                    fail({ .message = fmt::format("Downloaded trophy progress for {} is invalid.", id) });
                    return;
                }

                if (legacy_progress) {
                    std::vector<uint8_t> local_bytes;
                    np::trophy::Context local_context{};
                    fs::path local_path;
                    bool local_legacy = false;
                    if (read_trophy_progress_bytes(emuenv, id, local_bytes, local_context, local_path, local_legacy)
                        && !local_legacy) {
                        if (!local_context.load_legacy_trophy_progress_file(bytes, true)
                            || !valid_trophy_context(local_context)) {
                            fail({ .message = fmt::format("Downloaded legacy trophy progress for {} does not match the local configuration.", id) });
                            return;
                        }
                        context = std::move(local_context);
                    } else {
                        std::string write_error;
                        const auto remote = remote_progress.find(id);
                        const time_t last_updated = remote == remote_progress.end() ? 0 : remote->second.last_updated;
                        if (!store_legacy_trophy_progress(emuenv, id, bytes, last_updated, write_error)) {
                            fail({ .message = fmt::format("Could not save legacy trophy progress for {}: {}", id, write_error) });
                            return;
                        }
                        sync_downloaded.push_back(id);
                        ++completed_operations;
                        update_progress();
                        continue;
                    }
                }

                const auto title_data_path = np::trophy::detail::trophy_title_data_directory(
                    emuenv.vita_fs_path, user_id, id);
                const auto title_file = title_data_path / "TRPTITLE.DAT";
                const auto transaction_file = title_data_path / "TRPTRANS.DAT";
                const auto title_backup = title_data_path / "TRPTITLE_v3kn_backup.DAT";
                const auto transaction_backup = title_data_path / "TRPTRANS_v3kn_backup.DAT";
                if (fs::exists(title_backup) || fs::exists(transaction_backup)) {
                    fail({ .message = fmt::format("A Trophy recovery backup already exists for {}. Restore or move it before retrying.", id) });
                    return;
                }
                const bool had_title = fs::is_regular_file(title_file);
                const bool had_transaction = fs::is_regular_file(transaction_file);
                if (had_title)
                    fs::copy_file(title_file, title_backup);
                if (had_transaction)
                    fs::copy_file(transaction_file, transaction_backup);
                if (!context.save_trophy_progress_file()) {
                    std::error_code restore_error;
                    if (had_title)
                        fs::copy_file(title_backup, title_file, fs::copy_options::overwrite_existing, restore_error);
                    else
                        fs::remove(title_file, restore_error);
                    if (!restore_error) {
                        if (had_transaction)
                            fs::copy_file(transaction_backup, transaction_file, fs::copy_options::overwrite_existing, restore_error);
                        else
                            fs::remove(transaction_file, restore_error);
                    }
                    if (had_title)
                        fs::remove(title_backup);
                    if (had_transaction)
                        fs::remove(transaction_backup);
                    const auto suffix = restore_error ? fmt::format(" Recovery also failed: {}", restore_error.message()) : "";
                    fail({ .message = fmt::format("Could not save downloaded trophy progress for {}.{}", id, suffix) });
                    return;
                }
                std::error_code cleanup_error;
                if (had_title)
                    fs::remove(title_backup, cleanup_error);
                if (had_transaction && !cleanup_error)
                    fs::remove(transaction_backup, cleanup_error);
                if (cleanup_error) {
                    fail({ .message = fmt::format("Downloaded Trophy data for {} was saved, but its recovery backup could not be removed: {}", id, cleanup_error.message()) });
                    return;
                }
                if (const auto remote = remote_progress.find(id); remote != remote_progress.end() && remote->second.last_updated > 0) {
                    std::error_code timestamp_error;
                    fs::last_write_time(title_file, fs_utils::to_file_time(remote->second.last_updated), timestamp_error);
                    if (timestamp_error)
                        LOG_WARN("Could not restore Trophy timestamp for {}: {}", id, timestamp_error.message());
                }
                sync_downloaded.push_back(id);
                ++completed_operations;
                update_progress();
            }

            for (const auto &id : to_upload) {
                if (sync_cancel || !account_matches())
                    break;
                np::trophy::Context context{};
                std::vector<uint8_t> bytes;
                fs::path upload_path;
                bool legacy_format = false;
                if (!read_trophy_progress_bytes(emuenv, id, bytes, context, upload_path, legacy_format)) {
                    LOG_WARN("Skipping unavailable trophy progress for {}", id);
                    ++completed_operations;
                    update_progress();
                    continue;
                }
                if (!fs::is_regular_file(upload_path)) {
                    LOG_WARN("Trophy progress file does not exist for {}", id);
                    ++completed_operations;
                    update_progress();
                    continue;
                }

                const auto local_info = local_progress.at(id);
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
                auto progress = np_node.child("progress");
                if (!progress)
                    progress = np_node.append_child("progress");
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
                for (const auto &trophy_id : local_info.unlocked_ids) {
                    if (!unlocked.find_child_by_attribute("trophy", "id", trophy_id.c_str()))
                        unlocked.append_child("trophy").append_attribute("id").set_value(trophy_id.c_str());
                }

                std::stringstream metadata;
                document.save(metadata);
                const auto url = get_v3kn_server_url(user_info.host,
                    fmt::format("v3kn/upload_file?type=trophy&id={}", id));
                const auto response = net_utils::upload_file(url, fs_utils::path_to_utf8(upload_path),
                    user_info.token, metadata.str());
                handle_v3kn_status(emuenv, response, &user_info);
                if (!response.is_success() || !response.body.starts_with("OK:")) {
                    fail(get_v3kn_error(response));
                    return;
                }
                ++completed_operations;
                update_progress();
            }
            sync_progress = 1.f;
        } catch (const fs::filesystem_error &error) {
            fail({ .message = fmt::format("Trophy synchronization filesystem error: {}", error.what()) });
        }
    }).detach();
}

} // namespace

void start_trophy_sync(EmuEnvState &emuenv, std::map<std::string, TrophySync> trophy_progress,
    std::atomic<float> &sync_progress, std::atomic<bool> &sync_cancel,
    std::vector<std::string> &sync_downloaded, TrophySyncErrorCallback on_error) {
    start_trophy_sync_internal(emuenv, std::move(trophy_progress), sync_progress, sync_cancel,
        sync_downloaded, std::move(on_error));
}

void start_trophy_auto_sync(EmuEnvState &emuenv, TrophySyncErrorCallback on_error) {
    if (!is_v3kn_logged_in())
        return;
    static std::atomic<float> progress{ 0.f };
    static std::atomic<bool> cancel{ false };
    static std::vector<std::string> downloaded;
    start_trophy_sync_internal(emuenv, {}, progress, cancel, downloaded, std::move(on_error));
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

} // namespace v3kn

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

#include <np/trophy/collection.h>

#include <io/functions.h>
#include <io/io.h>
#include <np/trophy/trophy_mount.h>
#include <util/fs.h>
#include <util/log.h>
#include <vfs/mounts.h>

#include <fmt/format.h>
#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string_view>
#include <system_error>
#include <tuple>

namespace np::trophy {
static bool valid_trophy_comm_id(const std::string &id);

static bool is_missing_path_error(const std::error_code &error) {
    return error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
}

static bool is_regular_file_if_present(const fs::path &path, std::error_code &error) {
    const bool is_file = fs::is_regular_file(path, error);
    if (is_missing_path_error(error))
        error.clear();
    return is_file;
}

fs::path trophy_base_path(const CollectionSource &source, const char *device) {
    return source.vita_fs_path / device / "user" / source.user_id / "trophy";
}

bool move_trophy_data_file_to_backup(const fs::path &vita_fs_path, const std::string &user_id,
    const std::string &title_id, const std::string &filename, std::string *error_message) {
    if (error_message)
        error_message->clear();
    const auto ux0_user_path = vita_fs_path / "ux0/user" / fs_utils::utf8_to_path(user_id);
    const auto source_path = ux0_user_path / "trophy/data" / fs_utils::utf8_to_path(title_id)
        / fs_utils::utf8_to_path(filename);
    const auto backup_path = ux0_user_path / "trophy_BK/data" / fs_utils::utf8_to_path(title_id)
        / fs_utils::utf8_to_path(filename);
    std::error_code error;
    fs::create_directories(backup_path.parent_path(), error);
    if (error) {
        if (error_message)
            *error_message = error.message();
        LOG_ERROR("Could not create Trophy backup directory {}: {}",
            fs_utils::path_to_utf8(backup_path.parent_path()), error.message());
        return false;
    }
    fs::rename(source_path, backup_path, error);
    if (error == std::errc::no_such_file_or_directory)
        return true;
    if (error) {
        if (error_message)
            *error_message = error.message();
        LOG_ERROR("Could not rename Trophy file {} to {}: {}", fs_utils::path_to_utf8(source_path),
            fs_utils::path_to_utf8(backup_path), error.message());
        return false;
    }
    return true;
}

void initialize_locked_progress(Context &context) {
    std::fill_n(context.trophy_progress, MAX_TROPHIES >> 5, 0);
    std::fill_n(context.trophy_availability, MAX_TROPHIES >> 5, 0);
    context.group_count = 0;
    context.trophy_count = 0;
    context.group_mask = 0;
    context.conf_version = 0;
    context.trophy_set_version = 0;
    context.platinum_trophy_id = SCE_NP_TROPHY_INVALID_TROPHY_ID;
    context.trophy_count_by_group.fill(0);
    context.trophy_group_ids.fill(-1);
    context.platinum_trophy_links.fill(-1);
    context.unlocked_local_timestamps.fill(0);
    context.unlocked_secure_timestamps.fill(0);
    context.trophy_kinds.fill(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_UNKNOWN);
}

int parse_grade(const char trophy_type) {
    using G = SceNpTrophyGrade;
    switch (trophy_type) {
    case 'B': return static_cast<int>(G::SCE_NP_TROPHY_GRADE_BRONZE);
    case 'S': return static_cast<int>(G::SCE_NP_TROPHY_GRADE_SILVER);
    case 'G': return static_cast<int>(G::SCE_NP_TROPHY_GRADE_GOLD);
    case 'P': return static_cast<int>(G::SCE_NP_TROPHY_GRADE_PLATINUM);
    default: return static_cast<int>(G::SCE_NP_TROPHY_GRADE_UNKNOWN);
    }
}

bool is_valid_trophy_id(const int trophy_id) {
    return trophy_id >= 0 && trophy_id < static_cast<int>(MAX_TROPHIES);
}

bool is_valid_grade_index(const int grade) {
    return grade >= 0 && grade < static_cast<int>(CollectionSnapshot{}.grade_unlocked.size());
}

std::vector<std::string> list_collection_ids(const CollectionSource &source, bool migrate_legacy_configurations) {
    if (migrate_legacy_configurations)
        migrate_legacy_collection_configurations(source);
    std::vector<std::string> ids;

    const fs::path conf_root = trophy_base_path(source, "ur0") / "conf";
    if (!fs::exists(conf_root) || fs::is_empty(conf_root))
        return ids;

    for (const auto &entry : fs::directory_iterator(conf_root)) {
        if (!fs::is_directory(entry))
            continue;
        const std::string id = entry.path().filename().string();
        std::error_code file_error;
        const bool has_manifest = is_regular_file_if_present(entry.path() / "TROP.SFM", file_error);
        if (file_error)
            LOG_WARN("Could not inspect Trophy manifest {}: {}", fs_utils::path_to_utf8(entry.path() / "TROP.SFM"), file_error.message());
        if (has_manifest && std::find(ids.begin(), ids.end(), id) == ids.end())
            ids.push_back(id);
    }

    return ids;
}

std::vector<std::string> list_collection_progress_ids(const CollectionSource &source) {
    std::vector<std::string> ids;
    if (!detail::is_plain_component(source.user_id))
        return ids;

    for (const char *device : { "ur0", "ux0" }) {
        const auto data_root = trophy_base_path(source, device) / "data";
        std::error_code scan_error;
        if (!fs::is_directory(data_root, scan_error)) {
            if (is_missing_path_error(scan_error))
                scan_error.clear();
            else if (scan_error)
                LOG_WARN("Could not inspect {} Trophy progress directory: {}", device, scan_error.message());
            continue;
        }

        fs::directory_iterator entry(data_root, scan_error), end;
        for (; entry != end && !scan_error; entry.increment(scan_error)) {
            std::error_code entry_error;
            if (!entry->is_directory(entry_error)) {
                if (entry_error)
                    LOG_WARN("Could not inspect Trophy progress directory {}: {}",
                        fs_utils::path_to_utf8(entry->path()), entry_error.message());
                continue;
            }

            const auto id = entry->path().filename().string();
            if (!valid_trophy_comm_id(id))
                continue;

            const auto has_file = [](const fs::path &path) {
                std::error_code file_error;
                const bool found = is_regular_file_if_present(path, file_error);
                if (file_error)
                    LOG_WARN("Could not inspect Trophy progress file {}: {}",
                        fs_utils::path_to_utf8(path), file_error.message());
                return found;
            };
            const bool has_native_progress = has_file(entry->path() / "TRPTITLE.DAT");
            const bool has_legacy_progress = std::string_view(device) == "ux0"
                && has_file(entry->path() / "TROPUSR.DAT");
            const bool has_progress = has_native_progress || has_legacy_progress;
            if (has_progress && std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
        }
        if (scan_error)
            LOG_WARN("Could not scan {} Trophy progress directories: {}", device, scan_error.message());
    }

    return ids;
}

static CollectionProgressStatus read_collection_progress_file(IOState &io, const fs::path &vita_fs_path,
    const std::string &user_id, const std::string &np_com_id, std::vector<uint8_t> &progress_file,
    bool &legacy_format, fs::path *modified_path, bool &ur0_read_error) {
    progress_file.clear();
    legacy_format = false;
    ur0_read_error = false;
    if (user_id.empty() || np_com_id.empty()) {
        LOG_ERROR("Cannot load Trophy progress without a user ID and title ID");
        return CollectionProgressStatus::Error;
    }

    const auto ur0_data_path = detail::trophy_title_data_directory(vita_fs_path, user_id, np_com_id);
    std::error_code pfs_error;
    const bool has_ur0_pfs = is_regular_file_if_present(ur0_data_path / "sce_pfs" / "files.db", pfs_error);
    if (pfs_error) {
        LOG_ERROR("Could not inspect UR0 Trophy PFS data for {}: {}", np_com_id, pfs_error.message());
        return CollectionProgressStatus::Error;
    }
    if (has_ur0_pfs) {
        detail::TrophyMount mount(io, ur0_data_path, "trophy_dat0:", np_com_id);
        if (!mount)
            return CollectionProgressStatus::Error;

        int open_error = 0;
        if (read_file_to_buffer(io, "trophy_dat0:TRPTITLE.DAT", vita_fs_path, progress_file,
                "trophy_collection", 4 * 1024 * 1024, &open_error, true)) {
            if (modified_path)
                *modified_path = ur0_data_path / "TRPTITLE.DAT";
            return CollectionProgressStatus::Found;
        }
        if (open_error != SCE_ERROR_ERRNO_ENOENT) {
            if (open_error != SCE_ERROR_ERRNO_EIO) {
                LOG_ERROR("Failed to read trophy_dat0:TRPTITLE.DAT for {} (open error {})", np_com_id, open_error);
                return CollectionProgressStatus::Error;
            }
            ur0_read_error = true;
            LOG_WARN("Could not read native UR0 Trophy progress for {} (open error {}); trying UX0 fallback",
                np_com_id, open_error);
        }
    }

    const auto ux0_data_path = vita_fs_path / "ux0" / "user" / fs_utils::utf8_to_path(user_id)
        / "trophy" / "data" / fs_utils::utf8_to_path(np_com_id);
    const std::string ux0_directory = "ux0:user/" + user_id + "/trophy/data/" + np_com_id + "/";
    for (const auto &[filename, legacy, max_size] : {
             std::tuple{ "TRPTITLE.DAT", false, size_t{ 4 * 1024 * 1024 } },
             std::tuple{ "TROPUSR.DAT", true, size_t{ 4096 } } }) {
        const auto source_path = ux0_data_path / filename;
        std::error_code source_error;
        const bool source_exists = is_regular_file_if_present(source_path, source_error);
        if (source_error) {
            LOG_ERROR("Could not inspect {} for {}: {}", fs_utils::path_to_utf8(source_path), np_com_id, source_error.message());
            return CollectionProgressStatus::Error;
        }
        if (!source_exists)
            continue;

        const std::string path = ux0_directory + filename;
        int open_error = 0;
        if (read_file_to_buffer(io, path.c_str(), vita_fs_path, progress_file,
                "trophy_collection", max_size, &open_error, true)) {
            legacy_format = legacy;
            if (modified_path)
                *modified_path = source_path;
            return CollectionProgressStatus::Found;
        }
        if (open_error != SCE_ERROR_ERRNO_ENOENT) {
            LOG_ERROR("Failed to read {} for {} (open error {})", path, np_com_id, open_error);
            return CollectionProgressStatus::Error;
        }
    }

    if (ur0_read_error) {
        LOG_ERROR("Native UR0 Trophy progress for {} is unreadable and no usable UX0 fallback was found", np_com_id);
        return CollectionProgressStatus::Error;
    }
    return CollectionProgressStatus::Missing;
}

CollectionProgressStatus load_collection_progress_context(const CollectionSource &source,
    const std::string &np_com_id, Context &context, fs::path *modified_path, bool *progress_migrated,
    std::string *error_message) {
    if (error_message)
        error_message->clear();
    if (progress_migrated)
        *progress_migrated = false;
    const auto fail = [&](const std::string &message) {
        if (error_message)
            *error_message = message;
        LOG_ERROR("Could not load Trophy progress for {}: {}", np_com_id, message);
        return CollectionProgressStatus::Error;
    };
    if (!source.io || source.user_id.empty() || !valid_trophy_comm_id(np_com_id)) {
        return fail("invalid source or title ID");
    }

    std::lock_guard progress_lock(source.io->trophy_progress_mutex);
    Context loaded = context;
    loaded.io = source.io;
    loaded.vita_fs_path = source.vita_fs_path;
    loaded.trophy_progress_output_file_path = "trophy_dat0:";
    std::copy_n(np_com_id.begin(), 9, loaded.comm_id.data);
    loaded.comm_id.term = '_';
    loaded.comm_id.num = static_cast<uint8_t>((np_com_id[10] - '0') * 10 + np_com_id[11] - '0');

    std::vector<uint8_t> bytes;
    bool legacy_format = false;
    fs::path source_path;
    bool ur0_read_error = false;
    const auto status = read_collection_progress_file(*source.io, source.vita_fs_path,
        source.user_id, np_com_id, bytes, legacy_format, &source_path, ur0_read_error);
    if (status == CollectionProgressStatus::Error)
        return fail("could not read native or legacy progress files");
    if (status == CollectionProgressStatus::Missing)
        return status;

    const auto ur0_data_path = detail::trophy_title_data_directory(source.vita_fs_path, source.user_id, np_com_id);
    const auto native_path = ur0_data_path / "TRPTITLE.DAT";
    const auto ux0_native_path = source.vita_fs_path / "ux0" / "user" / fs_utils::utf8_to_path(source.user_id)
        / "trophy" / "data" / fs_utils::utf8_to_path(np_com_id) / "TRPTITLE.DAT";
    const auto ux0_title_data_path = ux0_native_path.parent_path();
    const auto ux0_data_root = ux0_title_data_path.parent_path();

    const auto move_file_to_backup = [&](const std::string &filename) {
        std::string backup_error;
        if (move_trophy_data_file_to_backup(source.vita_fs_path, source.user_id, np_com_id, filename, &backup_error))
            return true;
        fail(backup_error.empty() ? "could not move Trophy data to backup" : backup_error);
        return false;
    };

    bool migration_succeeded = false;
    if (legacy_format) {
        std::string migration_error;
        if (!loaded.migrate_legacy_trophy_progress_file(bytes, &migration_error)) {
            if (migration_error == "could not write native TRPTITLE.DAT and TRPTRANS.DAT files"
                || migration_error == "could not prepare TRPUSER.DAT before conversion") {
                LOG_WARN("Using legacy Trophy progress for {} without removing its source: {}",
                    np_com_id, migration_error);
                if (modified_path)
                    *modified_path = source_path;
                context = std::move(loaded);
                return CollectionProgressStatus::Found;
            }
            return fail(migration_error.empty() ? "legacy progress conversion failed" : migration_error);
        }
        migration_succeeded = true;
        if (progress_migrated)
            *progress_migrated = true;
    } else {
        if (!loaded.load_trophy_progress_file(bytes)) {
            return fail("native progress data is invalid");
        }

        if (source_path != native_path) {
            std::error_code timestamp_error;
            const auto source_timestamp = fs::last_write_time(source_path, timestamp_error);
            if (timestamp_error)
                LOG_WARN("Could not read Trophy progress timestamp for {}: {}", np_com_id, timestamp_error.message());
            if (!loaded.save_trophy_progress_file()) {
                return fail("could not write native TRPTITLE.DAT and TRPTRANS.DAT to ur0");
            }
            migration_succeeded = true;
            if (!timestamp_error) {
                const auto native_timestamp_path = native_path;
                fs::last_write_time(native_timestamp_path, source_timestamp, timestamp_error);
                if (timestamp_error)
                    LOG_WARN("Could not preserve Trophy progress timestamp for {}: {}", np_com_id, timestamp_error.message());
            }
            if (progress_migrated)
                *progress_migrated = true;
        }
    }

    if (migration_succeeded) {
        std::string cleanup_error;
        if (!loaded.move_legacy_trophy_progress_file_to_backup(&cleanup_error))
            return fail(cleanup_error.empty() ? "could not move legacy TROPUSR.DAT to backup" : cleanup_error);

        if (!move_file_to_backup("TRPTITLE.DAT") || !move_file_to_backup("TRPTRANS.DAT"))
            return CollectionProgressStatus::Error;

        std::error_code directory_error;
        if (fs::is_empty(ux0_title_data_path, directory_error)) {
            fs::remove(ux0_title_data_path, directory_error);
            if (directory_error)
                LOG_WARN("Could not remove empty UX0 Trophy directory {}: {}",
                    fs_utils::path_to_utf8(ux0_title_data_path), directory_error.message());
        } else if (directory_error) {
            LOG_WARN("Could not inspect UX0 Trophy directory {}: {}",
                fs_utils::path_to_utf8(ux0_title_data_path), directory_error.message());
        } else {
            LOG_WARN("Keeping non-empty UX0 Trophy directory after conversion: {}",
                fs_utils::path_to_utf8(ux0_title_data_path));
        }

        directory_error.clear();
        if (fs::is_empty(ux0_data_root, directory_error)) {
            fs::remove(ux0_data_root, directory_error);
            if (directory_error)
                LOG_WARN("Could not remove empty UX0 Trophy data directory {}: {}",
                    fs_utils::path_to_utf8(ux0_data_root), directory_error.message());
        } else if (directory_error) {
            LOG_WARN("Could not inspect UX0 Trophy data directory {}: {}",
                fs_utils::path_to_utf8(ux0_data_root), directory_error.message());
        }
    }

    if (modified_path)
        *modified_path = native_path;
    context = std::move(loaded);
    return CollectionProgressStatus::Found;
}

bool load_collection(const CollectionSource &source, const std::string &np_com_id, CollectionSnapshot &snapshot,
    const Context *progress_context) {
    if (!source.io) {
        LOG_ERROR("Failed to load trophy collection {}: missing IO state", np_com_id);
        return false;
    }

    const fs::path ur0_base = trophy_base_path(source, "ur0");
    const fs::path ux0_base = trophy_base_path(source, "ux0");
    const fs::path ur0_conf_path = ur0_base / "conf" / np_com_id;
    const fs::path ux0_conf_path = ux0_base / "conf" / np_com_id;
    const auto find_conf_file = [&](const std::string &name) {
        const fs::path ur0_file = ur0_conf_path / name;
        if (fs::is_regular_file(ur0_file))
            return ur0_file;
        return ux0_conf_path / name;
    };
    CollectionSnapshot loaded;
    loaded.np_com_id = np_com_id;
    if (progress_context) {
        loaded.context = *progress_context;
    } else {
        initialize_locked_progress(loaded.context);
    }
    loaded.context.io = source.io;
    loaded.context.vita_fs_path = source.vita_fs_path;
    loaded.context.trophy_progress_output_file_path = "trophy_dat0:";
    if (np_com_id.size() == 12 && np_com_id[9] == '_') {
        std::copy_n(np_com_id.begin(), 9, loaded.context.comm_id.data);
        loaded.context.comm_id.term = '_';
        loaded.context.comm_id.num = static_cast<uint8_t>((np_com_id[10] - '0') * 10 + (np_com_id[11] - '0'));
    }

    if (!progress_context) {
        const auto progress_status = load_collection_progress_context(source, np_com_id, loaded.context);
        if (progress_status == CollectionProgressStatus::Error)
            return false;
        if (progress_status == CollectionProgressStatus::Missing)
            LOG_INFO("Trophy progress files missing for {}; showing all trophies as locked", np_com_id);
    }

    const auto localized_sfm = fmt::format("TROP_{:0>2d}.SFM", source.lang);
    const fs::path localized_sfm_path = find_conf_file(localized_sfm);
    const fs::path sfm_path = fs::is_regular_file(localized_sfm_path)
        ? localized_sfm_path
        : find_conf_file("TROP.SFM");

    std::error_code sfm_error;
    if (!is_regular_file_if_present(sfm_path, sfm_error)) {
        if (sfm_error)
            LOG_ERROR("Could not inspect Trophy manifest {}: {}", fs_utils::path_to_utf8(sfm_path), sfm_error.message());
        return false;
    }

    std::ifstream sfm_file(sfm_path, std::ios::binary);
    if (!sfm_file) {
        LOG_ERROR("Failed to open {}", sfm_path);
        return false;
    }
    const std::string sfm_contents((std::istreambuf_iterator<char>(sfm_file)), std::istreambuf_iterator<char>());
    if (sfm_file.bad()) {
        LOG_ERROR("Failed to read {}", sfm_path);
        return false;
    }

    pugi::xml_document doc;
    if (!doc.load_buffer(sfm_contents.data(), sfm_contents.size())) {
        LOG_ERROR("Failed to parse {}", sfm_path);
        return false;
    }

    const auto root = doc.child("trophyconf");
    if (!root) {
        LOG_ERROR("Trophy configuration {} has no trophyconf root", sfm_path);
        return false;
    }
    if (loaded.context.trophy_count == 0) {
        const fs::path metadata_path = find_conf_file("TROP.SFM");
        std::string metadata = sfm_contents;
        if (metadata_path != sfm_path && fs::is_regular_file(metadata_path)) {
            std::ifstream metadata_file(metadata_path, std::ios::binary);
            if (!metadata_file) {
                LOG_ERROR("Failed to open {}", metadata_path);
                return false;
            }
            metadata.assign(std::istreambuf_iterator<char>(metadata_file), std::istreambuf_iterator<char>());
            if (metadata_file.bad()) {
                LOG_ERROR("Failed to read {}", metadata_path);
                return false;
            }
        }
        if (!loaded.context.init_info_from_conf(metadata)) {
            LOG_ERROR("Failed to initialize Trophy metadata from {}", metadata_path);
            return false;
        }
    }

    loaded.title = root.child("title-name").text().as_string();
    loaded.detail = root.child("title-detail").text().as_string();
    const auto selected_icon = [&](const std::string &base_name) {
        const auto selected_name = localized_trophy_filename(base_name, source.lang,
            [&](const std::string &filename) { return fs::is_regular_file(find_conf_file(filename)); });
        return fs_utils::path_to_utf8(find_conf_file(selected_name));
    };
    loaded.icon_path = selected_icon("ICON0.PNG");

    std::map<std::string, size_t> groups_by_id;
    bool has_base_group = false;
    for (const auto &node : root.children("trophy")) {
        const int trophy_id = node.attribute("id").as_int(-1);
        const int group_id = is_valid_trophy_id(trophy_id)
            ? loaded.context.trophy_group_ids[static_cast<size_t>(trophy_id)]
            : node.attribute("gid").as_int(-1);
        if (group_id == -1) {
            has_base_group = true;
            break;
        }
    }
    if (has_base_group) {
        TrophyGroupRecord title_group;
        title_group.id = "-1";
        title_group.name = loaded.title;
        title_group.detail = loaded.detail;
        title_group.icon_path = loaded.icon_path;
        groups_by_id.emplace(title_group.id, loaded.groups.size());
        loaded.groups.push_back(std::move(title_group));
    }
    for (const auto &node : root.children("group")) {
        const int group_id = node.attribute("id").as_int(-1);
        if (group_id < 0 || group_id >= static_cast<int>(MAX_GROUPS)) {
            LOG_WARN("Ignoring out-of-range Trophy group {} in {}", node.attribute("id").as_string(), np_com_id);
            continue;
        }
        TrophyGroupRecord group;
        group.id = fmt::format("{:03}", group_id);
        group.name = node.child("name").text().as_string();
        group.detail = node.child("detail").text().as_string();
        group.icon_path = selected_icon(fmt::format("GR{}.PNG", group.id));
        groups_by_id.insert_or_assign(group.id, loaded.groups.size());
        loaded.groups.push_back(std::move(group));
    }

    for (const auto &node : root.children("trophy")) {
        TrophyRecord trophy;
        trophy.id = node.attribute("id").as_int(-1);
        const int group_id = is_valid_trophy_id(trophy.id)
            ? loaded.context.trophy_group_ids[static_cast<size_t>(trophy.id)]
            : node.attribute("gid").as_int(-1);
        if (group_id < -1 || group_id >= static_cast<int>(MAX_GROUPS)) {
            LOG_WARN("Ignoring trophy {} with out-of-range group in {}", node.attribute("id").as_string(), np_com_id);
            continue;
        }
        trophy.group_id = group_id == -1 ? "-1" : fmt::format("{:03}", group_id);
        const std::string hidden = node.attribute("hidden").as_string();
        trophy.hidden = !hidden.empty() && hidden.front() == 'y';
        trophy.name = node.child("name").text().as_string();
        trophy.detail = node.child("detail").text().as_string();
        const std::string trophy_type = node.attribute("ttype").as_string();
        trophy.grade = parse_grade(trophy_type.empty() ? '\0' : trophy_type.front());
        trophy.points = trophy_grade_points(static_cast<SceNpTrophyGrade>(trophy.grade));
        if (!is_valid_trophy_id(trophy.id)) {
            LOG_WARN("Ignoring out-of-range trophy id {} in {}", trophy.id, np_com_id);
            trophy.earned = false;
            trophy.timestamp = 0;
        } else {
            trophy.earned = loaded.context.is_trophy_unlocked(static_cast<uint32_t>(trophy.id));
            trophy.timestamp = trophy.earned ? loaded.context.unlocked_local_timestamps[static_cast<size_t>(trophy.id)] : 0;
        }
        trophy.icon_path = fs_utils::path_to_utf8(find_conf_file(fmt::format("TROP{:0>3d}.PNG", trophy.id)));

        if (trophy.earned) {
            loaded.unlocked++;
            if (is_valid_grade_index(trophy.grade))
                loaded.grade_unlocked[static_cast<size_t>(trophy.grade)]++;
            else
                LOG_WARN("Ignoring out-of-range trophy grade {} for trophy {} in {}", trophy.grade, trophy.id, np_com_id);
            loaded.points_earned += trophy.points;
        }
        loaded.points_total += trophy.points;

        if (const auto group_it = groups_by_id.find(trophy.group_id); group_it != groups_by_id.end()) {
            auto &group = loaded.groups[group_it->second];
            ++group.total;
            group.points_total += trophy.points;
            if (trophy.earned) {
                ++group.unlocked;
                group.points_earned += trophy.points;
                if (is_valid_grade_index(trophy.grade))
                    ++group.grade_unlocked[static_cast<size_t>(trophy.grade)];
            }
        }
        loaded.trophies.push_back(std::move(trophy));
    }

    for (auto &group : loaded.groups) {
        group.progress = trophy_progress_percentage(group.points_earned, group.points_total);
    }
    loaded.total = static_cast<int>(loaded.trophies.size());
    loaded.progress = trophy_progress_percentage(loaded.points_earned, loaded.points_total);
    snapshot = std::move(loaded);
    return true;
}

static bool valid_trophy_comm_id(const std::string &id) {
    return id.size() == 12 && id[9] == '_'
        && std::all_of(id.begin(), id.begin() + 9, [](unsigned char ch) { return std::isalnum(ch); })
        && std::isdigit(static_cast<unsigned char>(id[10]))
        && std::isdigit(static_cast<unsigned char>(id[11]));
}

static std::string trophy_conf_icon_base_name(const fs::path &path) {
    const auto filename = fs_utils::path_to_utf8(path.filename());
    const auto has_digits = [&filename](size_t begin, size_t end) {
        return std::all_of(filename.begin() + begin, filename.begin() + end,
            [](char ch) { return ch >= '0' && ch <= '9'; });
    };
    if (filename == "ICON0.PNG")
        return filename;
    if (filename.size() == 12 && filename.starts_with("ICON0_") && has_digits(6, 8) && filename.substr(8) == ".PNG")
        return "ICON0.PNG";
    if (filename.size() == 9 && filename.starts_with("GR") && has_digits(2, 5) && filename.substr(5) == ".PNG")
        return filename;
    if (filename.size() == 12 && filename.starts_with("GR") && has_digits(2, 5)
        && filename[5] == '_' && has_digits(6, 8) && filename.substr(8) == ".PNG")
        return filename.substr(0, 5) + ".PNG";
    return {};
}

static bool is_individual_trophy_icon(const fs::path &path) {
    const auto filename = fs_utils::path_to_utf8(path.filename());
    return filename.size() == 11 && filename.starts_with("TROP")
        && std::all_of(filename.begin() + 4, filename.begin() + 7,
            [](char ch) { return ch >= '0' && ch <= '9'; })
        && filename.substr(7) == ".PNG";
}

static bool is_trophy_sfm(std::string_view filename) {
    if (filename == "TROP.SFM")
        return true;
    return filename.size() == 11 && filename.starts_with("TROP_")
        && filename[5] >= '0' && filename[5] <= '9'
        && filename[6] >= '0' && filename[6] <= '9'
        && filename.substr(7) == ".SFM";
}

static bool move_trophy_conf_file(const fs::path &source, const fs::path &destination, const std::string &np_com_id) {
    std::error_code error;
    if (fs::exists(destination, error)) {
        if (error) {
            LOG_WARN("Could not inspect Trophy destination {} for {}: {}", fs_utils::path_to_utf8(destination), np_com_id, error.message());
            return false;
        }
        if (!fs::is_regular_file(destination)) {
            LOG_WARN("Trophy destination {} is not a regular file for {}", fs_utils::path_to_utf8(destination), np_com_id);
            return false;
        }
        fs::remove(source, error);
        if (error) {
            LOG_WARN("Could not remove duplicate Trophy file {} for {}: {}", fs_utils::path_to_utf8(source), np_com_id, error.message());
            return false;
        }
        return true;
    }
    if (error) {
        LOG_WARN("Could not inspect Trophy destination {} for {}: {}", fs_utils::path_to_utf8(destination), np_com_id, error.message());
        return false;
    }
    fs::rename(source, destination, error);
    if (error) {
        LOG_WARN("Could not move Trophy file {} to {} for {}: {}", fs_utils::path_to_utf8(source), fs_utils::path_to_utf8(destination), np_com_id, error.message());
        return false;
    }
    return true;
}

static bool rename_trophy_conf_file(const fs::path &source, const fs::path &destination, const std::string &np_com_id) {
    if (source == destination)
        return true;
    std::error_code error;
    if (fs::exists(destination, error)) {
        if (error || !fs::remove(destination, error) || error) {
            LOG_WARN("Could not replace Trophy file {} for {}: {}", fs_utils::path_to_utf8(destination),
                np_com_id, error ? error.message() : "destination could not be removed");
            return false;
        }
    } else if (error) {
        LOG_WARN("Could not inspect Trophy destination {} for {}: {}", fs_utils::path_to_utf8(destination), np_com_id, error.message());
        return false;
    }
    fs::rename(source, destination, error);
    if (error) {
        LOG_WARN("Could not rename Trophy file {} to {} for {}: {}", fs_utils::path_to_utf8(source), fs_utils::path_to_utf8(destination), np_com_id, error.message());
        return false;
    }
    return true;
}

static bool write_trophy_conf_parameter(const fs::path &path, const std::vector<uint8_t> &parameter_data) {
    std::ofstream parameter_file(path, std::ios::binary);
    if (!parameter_file) {
        LOG_ERROR("Could not create Trophy parameter file {}", fs_utils::path_to_utf8(path));
        return false;
    }
    parameter_file.write(reinterpret_cast<const char *>(parameter_data.data()),
        static_cast<std::streamsize>(parameter_data.size()));
    if (!parameter_file) {
        LOG_ERROR("Could not write Trophy parameter file {}", fs_utils::path_to_utf8(path));
        return false;
    }
    return true;
}

void migrate_legacy_collection_configurations(const CollectionSource &source) {
    if (!detail::is_plain_component(source.user_id))
        return;
    std::unique_lock<std::recursive_mutex> progress_lock;
    if (source.io)
        progress_lock = std::unique_lock<std::recursive_mutex>(source.io->trophy_progress_mutex);
    const auto ur0_trophy_path = source.vita_fs_path / "ur0/user" / source.user_id / "trophy";
    const auto ux0_trophy_path = source.vita_fs_path / "ux0/user" / source.user_id / "trophy";
    const auto ur0_conf_path = ur0_trophy_path / "conf";
    const auto ux0_conf_path = ux0_trophy_path / "conf";

    std::vector<std::string> conf_ids;
    for (const auto &conf_root : { ur0_conf_path, ux0_conf_path }) {
        std::error_code root_error;
        if (!fs::is_directory(conf_root, root_error)) {
            if (root_error && !is_missing_path_error(root_error))
                LOG_WARN("Could not inspect Trophy configuration directory {}: {}", fs_utils::path_to_utf8(conf_root), root_error.message());
            continue;
        }

        std::error_code conf_scan_error;
        for (fs::directory_iterator entry(conf_root, conf_scan_error), end;
            entry != end && !conf_scan_error; entry.increment(conf_scan_error)) {
            std::error_code entry_error;
            if (!entry->is_directory(entry_error)) {
                if (entry_error)
                    LOG_WARN("Could not inspect Trophy configuration {}: {}", fs_utils::path_to_utf8(entry->path()), entry_error.message());
                continue;
            }
            const auto id = entry->path().filename().string();
            if (valid_trophy_comm_id(id) && std::find(conf_ids.begin(), conf_ids.end(), id) == conf_ids.end())
                conf_ids.push_back(id);
        }
        if (conf_scan_error)
            LOG_WARN("Could not scan Trophy configuration directory {}: {}", fs_utils::path_to_utf8(conf_root), conf_scan_error.message());
    }

    if (source.io) {
        for (const auto &id : conf_ids) {
            std::vector<uint8_t> progress_file;
            bool legacy_format = false;
            bool ur0_read_error = false;
            const auto progress_status = read_collection_progress_file(*source.io, source.vita_fs_path,
                source.user_id, id, progress_file, legacy_format, nullptr, ur0_read_error);
            if (progress_status != CollectionProgressStatus::Missing)
                continue;

            bool configuration_removed = true;
            for (const auto &path : { ur0_conf_path / id, ux0_conf_path / id }) {
                std::error_code remove_error;
                fs::remove_all(path, remove_error);
                if (remove_error) {
                    LOG_WARN("Could not remove Trophy configuration {} without progress data: {}",
                        fs_utils::path_to_utf8(path), remove_error.message());
                    configuration_removed = false;
                }
            }
            if (configuration_removed)
                LOG_INFO("Removed Trophy configuration for {} without progress data", id);
        }
    }

    if (!fs::is_directory(ux0_conf_path))
        return;

    const bool has_legacy_config = std::any_of(conf_ids.begin(), conf_ids.end(), [&](const std::string &id) {
        return fs::is_directory(ux0_conf_path / id);
    });
    if (!has_legacy_config)
        return;
    std::error_code scan_error;
    for (fs::directory_iterator entry(ux0_conf_path, scan_error), end; entry != end; entry.increment(scan_error)) {
        if (scan_error) {
            LOG_WARN("Could not scan legacy ux0 Trophy configurations: {}", scan_error.message());
            break;
        }
        if (!entry->is_directory())
            continue;
        const auto np_com_id = entry->path().filename().string();
        if (!valid_trophy_comm_id(np_com_id))
            continue;

        const auto ur0_title_conf_path = ur0_conf_path / np_com_id;
        std::error_code ur0_state_error;
        const bool ur0_conf_exists = fs::exists(ur0_title_conf_path, ur0_state_error);
        if (ur0_state_error) {
            LOG_WARN("Could not inspect ur0 Trophy configuration for {}: {}", np_com_id, ur0_state_error.message());
            continue;
        }
        if (ur0_conf_exists && !fs::is_directory(ur0_title_conf_path, ur0_state_error)) {
            if (ur0_state_error)
                LOG_WARN("Could not inspect ur0 Trophy configuration for {}: {}", np_com_id, ur0_state_error.message());
            else
                LOG_WARN("ur0 Trophy configuration path is not a directory for {}", np_com_id);
            continue;
        }
        if (ur0_state_error) {
            LOG_WARN("Could not inspect ur0 Trophy configuration for {}: {}", np_com_id, ur0_state_error.message());
            continue;
        }

        std::error_code create_error;
        fs::create_directories(ur0_title_conf_path, create_error);
        if (create_error) {
            LOG_WARN("Could not create ur0 Trophy configuration for {}: {}", np_com_id, create_error.message());
            continue;
        }

        const auto setup_sfm_path = entry->path() / "TROPCONF.SFM";
        bool setup_manifest_used = false;
        Context setup_context;
        const auto parse_setup_file = [&setup_context](const fs::path &path) {
            std::ifstream file(path, std::ios::binary);
            if (!file)
                return false;
            const std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            return !file.bad() && setup_context.init_info_from_conf(contents);
        };
        bool setup_parsed = false;
        if (fs::is_regular_file(setup_sfm_path)) {
            setup_parsed = parse_setup_file(setup_sfm_path);
            setup_manifest_used = setup_parsed;
            if (!setup_parsed)
                LOG_WARN("Could not parse Trophy setup SFM for {}", np_com_id);
        }
        if (!setup_parsed) {
            const auto metadata_sfm = localized_trophy_filename("TROP.SFM", source.lang,
                [&](const std::string &filename) {
                    return fs::is_regular_file(entry->path() / filename)
                        || fs::is_regular_file(ur0_title_conf_path / filename);
                });
            const auto metadata_path = fs::is_regular_file(entry->path() / metadata_sfm)
                ? entry->path() / metadata_sfm
                : ur0_title_conf_path / metadata_sfm;
            if (fs::is_regular_file(metadata_path))
                setup_parsed = parse_setup_file(metadata_path);
        }
        bool migration_complete = true;

        std::vector<fs::path> misplaced_icons;
        std::error_code asset_error;
        for (fs::directory_iterator asset(ur0_title_conf_path, asset_error), asset_end;
            asset != asset_end; asset.increment(asset_error)) {
            if (asset_error) {
                LOG_WARN("Could not scan ur0 Trophy icons for {}: {}", np_com_id, asset_error.message());
                migration_complete = false;
                break;
            }
            if (asset->is_regular_file() && is_individual_trophy_icon(asset->path()))
                misplaced_icons.push_back(asset->path());
        }
        for (const auto &icon : misplaced_icons)
            migration_complete &= move_trophy_conf_file(icon, entry->path() / icon.filename(), np_com_id);

        const auto has_sfm = [&](const fs::path &directory, const std::string &filename) {
            return fs::is_regular_file(directory / filename);
        };
        const auto selected_sfm_name = localized_trophy_filename("TROP.SFM", source.lang,
            [&](const std::string &filename) {
                return has_sfm(entry->path(), filename) || has_sfm(ur0_title_conf_path, filename);
            });
        const auto ur0_sfm_path = ur0_title_conf_path / "TROP.SFM";
        fs::path selected_sfm_path;
        if (selected_sfm_name == "TROP.SFM" && has_sfm(ur0_title_conf_path, selected_sfm_name))
            selected_sfm_path = ur0_sfm_path;
        else if (has_sfm(entry->path(), selected_sfm_name))
            selected_sfm_path = entry->path() / selected_sfm_name;
        else if (has_sfm(ur0_title_conf_path, selected_sfm_name))
            selected_sfm_path = ur0_title_conf_path / selected_sfm_name;
        bool sfm_ready = selected_sfm_path == ur0_sfm_path;
        if (!selected_sfm_path.empty() && !sfm_ready) {
            if (!rename_trophy_conf_file(selected_sfm_path, ur0_sfm_path, np_com_id))
                migration_complete = false;
            else
                sfm_ready = true;
        }

        std::vector<std::string> icon_bases{ "ICON0.PNG" };
        if (setup_parsed) {
            for (uint32_t group_id = 0; group_id < MAX_GROUPS; ++group_id)
                if (setup_context.group_mask & (1u << group_id))
                    icon_bases.push_back(fmt::format("GR{:03}.PNG", group_id));
        } else {
            for (const auto &directory : { entry->path(), ur0_title_conf_path }) {
                std::error_code directory_error;
                for (fs::directory_iterator asset(directory, directory_error), asset_end;
                    asset != asset_end; asset.increment(directory_error)) {
                    if (directory_error) {
                        LOG_WARN("Could not scan Trophy icons for {} in {}: {}", np_com_id,
                            fs_utils::path_to_utf8(directory), directory_error.message());
                        migration_complete = false;
                        break;
                    }
                    if (!asset->is_regular_file())
                        continue;
                    const auto base_name = trophy_conf_icon_base_name(asset->path());
                    if (!base_name.empty() && std::find(icon_bases.begin(), icon_bases.end(), base_name) == icon_bases.end())
                        icon_bases.push_back(base_name);
                }
            }
        }

        for (const auto &base_name : icon_bases) {
            const auto selected_name = localized_trophy_filename(base_name, source.lang,
                [&](const std::string &filename) {
                    return fs::is_regular_file(entry->path() / filename)
                        || fs::is_regular_file(ur0_title_conf_path / filename);
                });
            const auto ur0_selected = ur0_title_conf_path / selected_name;
            const auto ux0_selected = entry->path() / selected_name;
            const auto ur0_generic = ur0_title_conf_path / base_name;
            const auto ux0_generic = entry->path() / base_name;
            fs::path selected_icon;
            if (selected_name == base_name && fs::is_regular_file(ur0_generic))
                selected_icon = ur0_generic;
            else if (fs::is_regular_file(ux0_selected))
                selected_icon = ux0_selected;
            else if (fs::is_regular_file(ur0_selected))
                selected_icon = ur0_selected;
            else if (fs::is_regular_file(ux0_generic))
                selected_icon = ux0_generic;
            if (selected_icon.empty()) {
                std::vector<fs::path> unsupported_variants;
                std::error_code variant_error;
                for (fs::directory_iterator asset(ur0_title_conf_path, variant_error), asset_end;
                    asset != asset_end; asset.increment(variant_error)) {
                    if (variant_error) {
                        LOG_WARN("Could not scan ur0 Trophy icon variants for {}: {}", np_com_id, variant_error.message());
                        migration_complete = false;
                        break;
                    }
                    if (asset->is_regular_file() && trophy_conf_icon_base_name(asset->path()) == base_name
                        && fs_utils::path_to_utf8(asset->path().filename()) != base_name)
                        unsupported_variants.push_back(asset->path());
                }
                for (const auto &variant : unsupported_variants)
                    migration_complete &= move_trophy_conf_file(variant, entry->path() / variant.filename(), np_com_id);
                continue;
            }

            if (selected_icon != ur0_generic && !rename_trophy_conf_file(selected_icon, ur0_generic, np_com_id)) {
                migration_complete = false;
                continue;
            }
            std::vector<fs::path> other_variants;
            std::error_code variant_error;
            for (fs::directory_iterator asset(ur0_title_conf_path, variant_error), asset_end;
                asset != asset_end; asset.increment(variant_error)) {
                if (variant_error) {
                    LOG_WARN("Could not scan ur0 Trophy icon variants for {}: {}", np_com_id, variant_error.message());
                    migration_complete = false;
                    break;
                }
                if (!asset->is_regular_file())
                    continue;
                const auto filename = fs_utils::path_to_utf8(asset->path().filename());
                if (filename != base_name && trophy_conf_icon_base_name(asset->path()) == base_name)
                    other_variants.push_back(asset->path());
            }
            for (const auto &variant : other_variants)
                migration_complete &= move_trophy_conf_file(variant, entry->path() / variant.filename(), np_com_id);
            if (fs::is_regular_file(ux0_generic)) {
                std::error_code remove_error;
                fs::remove(ux0_generic, remove_error);
                if (remove_error)
                    LOG_WARN("Could not remove duplicate Trophy icon {} for {}: {}", fs_utils::path_to_utf8(ux0_generic), np_com_id, remove_error.message());
                migration_complete &= !remove_error;
            }
        }

        if (sfm_ready && fs::is_regular_file(ur0_sfm_path)) {
            for (const auto &directory : { ur0_title_conf_path, entry->path() }) {
                std::vector<fs::path> stale_sfms;
                std::error_code sfm_error;
                for (fs::directory_iterator asset(directory, sfm_error), asset_end;
                    asset != asset_end; asset.increment(sfm_error)) {
                    if (sfm_error) {
                        LOG_WARN("Could not scan Trophy SFMs for {} in {}: {}", np_com_id,
                            fs_utils::path_to_utf8(directory), sfm_error.message());
                        migration_complete = false;
                        break;
                    }
                    if (!asset->is_regular_file())
                        continue;
                    const auto filename = fs_utils::path_to_utf8(asset->path().filename());
                    if (is_trophy_sfm(filename) && (directory != ur0_title_conf_path || filename != "TROP.SFM"))
                        stale_sfms.push_back(asset->path());
                }
                for (const auto &stale_sfm : stale_sfms) {
                    std::error_code remove_error;
                    fs::remove(stale_sfm, remove_error);
                    if (remove_error)
                        LOG_WARN("Could not remove obsolete Trophy SFM {} for {}: {}", fs_utils::path_to_utf8(stale_sfm), np_com_id, remove_error.message());
                    migration_complete &= !remove_error;
                }
            }
        } else {
            LOG_WARN("Could not establish TROP.SFM in ur0 for {}; keeping legacy SFM files", np_com_id);
            migration_complete = false;
        }

        const auto ur0_parameter_path = ur0_title_conf_path / "TRPPARAM.INI";
        const auto ux0_parameter_path = entry->path() / "TRPPARAM.INI";
        std::error_code ur0_parameter_error;
        const bool has_ur0_parameter = is_regular_file_if_present(ur0_parameter_path, ur0_parameter_error);
        std::error_code ux0_parameter_error;
        const bool has_ux0_parameter = is_regular_file_if_present(ux0_parameter_path, ux0_parameter_error);
        if (ur0_parameter_error || ux0_parameter_error) {
            LOG_WARN("Could not inspect Trophy parameter files for {}: {}", np_com_id,
                ur0_parameter_error ? ur0_parameter_error.message() : ux0_parameter_error.message());
            migration_complete = false;
        } else if (has_ux0_parameter && !has_ur0_parameter) {
            std::error_code copy_error;
            fs::copy_file(ux0_parameter_path, ur0_parameter_path, fs::copy_options::none, copy_error);
            if (copy_error) {
                LOG_WARN("Could not copy Trophy parameter file to ur0 for {}: {}", np_com_id, copy_error.message());
                migration_complete = false;
            }
        } else if (has_ur0_parameter && !has_ux0_parameter) {
            std::error_code copy_error;
            fs::copy_file(ur0_parameter_path, ux0_parameter_path, fs::copy_options::none, copy_error);
            if (copy_error) {
                LOG_WARN("Could not copy Trophy parameter file to ux0 for {}: {}", np_com_id, copy_error.message());
                migration_complete = false;
            }
        } else if (!has_ur0_parameter && !has_ux0_parameter) {
            if (!parse_setup_file(ur0_sfm_path)) {
                LOG_ERROR("Could not parse migrated Trophy manifest to create parameter files for {}", np_com_id);
                migration_complete = false;
            } else {
                const auto parameter_data = make_trophy_param_ini(np_com_id, setup_context.trophy_set_version, source.lang);
                migration_complete &= write_trophy_conf_parameter(ur0_parameter_path, parameter_data);
                migration_complete &= write_trophy_conf_parameter(ux0_parameter_path, parameter_data);
            }
        }

        if (setup_manifest_used && migration_complete) {
            std::error_code remove_error;
            fs::remove(setup_sfm_path, remove_error);
            if (remove_error)
                LOG_WARN("Could not remove migrated Trophy setup SFM for {}: {}", np_com_id, remove_error.message());
            if (!remove_error) {
                remove_error.clear();
                fs::remove(ur0_title_conf_path / "TROPCONF.SFM", remove_error);
                if (remove_error)
                    LOG_WARN("Could not remove duplicate Trophy setup SFM in ur0 for {}: {}", np_com_id, remove_error.message());
            }
        } else if (setup_manifest_used) {
            LOG_WARN("Keeping Trophy setup SFM for {} because its configuration migration was incomplete", np_com_id);
        }
    }
}

} // namespace np::trophy

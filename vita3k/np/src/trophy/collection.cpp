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
#include <tuple>

namespace np::trophy {
fs::path trophy_base_path(const CollectionSource &source, const char *device) {
    return source.vita_fs_path / device / "user" / source.user_id / "trophy";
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

std::vector<std::string> list_collection_ids(const CollectionSource &source) {
    std::vector<std::string> ids;

    for (const char *device : { "ur0", "ux0" }) {
        const fs::path conf_root = trophy_base_path(source, device) / "conf";
        if (!fs::exists(conf_root) || fs::is_empty(conf_root))
            continue;

        for (const auto &entry : fs::directory_iterator(conf_root)) {
            if (!fs::is_directory(entry))
                continue;
            const std::string id = entry.path().filename().string();
            if (std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
        }
    }

    return ids;
}

CollectionProgressStatus load_collection_progress_file(IOState &io, const fs::path &vita_fs_path,
    const std::string &user_id, const std::string &np_com_id, std::vector<uint8_t> &progress_file,
    bool &legacy_format, fs::path *modified_path) {
    progress_file.clear();
    legacy_format = false;
    if (user_id.empty() || np_com_id.empty()) {
        LOG_ERROR("Cannot load Trophy progress without a user ID and title ID");
        return CollectionProgressStatus::Error;
    }

    const auto ur0_data_path = detail::trophy_title_data_directory(vita_fs_path, user_id, np_com_id);
    {
        detail::TrophyMount mount(io, ur0_data_path, "trophy_dat0:", np_com_id);
        if (!mount)
            return CollectionProgressStatus::Error;

        int open_error = 0;
        if (read_file_to_buffer(io, "trophy_dat0:/TRPTITLE.DAT", vita_fs_path, progress_file,
                "trophy_collection", 4 * 1024 * 1024, &open_error, true)) {
            if (modified_path)
                *modified_path = ur0_data_path / "TRPTITLE.DAT";
            return CollectionProgressStatus::Found;
        }
        if (open_error != SCE_ERROR_ERRNO_ENOENT) {
            LOG_ERROR("Failed to read trophy_dat0:/TRPTITLE.DAT for {} (open error {})", np_com_id, open_error);
            return CollectionProgressStatus::Error;
        }
    }

    const auto ux0_data_path = vita_fs_path / "ux0" / "user" / fs_utils::utf8_to_path(user_id)
        / "trophy" / "data" / fs_utils::utf8_to_path(np_com_id);
    const std::string ux0_directory = "ux0:user/" + user_id + "/trophy/data/" + np_com_id + "/";
    for (const auto &[filename, legacy, max_size] : {
             std::tuple{ "TRPTITLE.DAT", false, size_t{ 4 * 1024 * 1024 } },
             std::tuple{ "TROPUSR.DAT", true, size_t{ 4096 } } }) {
        const std::string path = ux0_directory + filename;
        int open_error = 0;
        if (read_file_to_buffer(io, path.c_str(), vita_fs_path, progress_file,
                "trophy_collection", max_size, &open_error, true)) {
            legacy_format = legacy;
            if (modified_path)
                *modified_path = ux0_data_path / filename;
            return CollectionProgressStatus::Found;
        }
        if (open_error != SCE_ERROR_ERRNO_ENOENT) {
            LOG_ERROR("Failed to read {} for {} (open error {})", path, np_com_id, open_error);
            return CollectionProgressStatus::Error;
        }
    }

    return CollectionProgressStatus::Missing;
}

bool load_collection(const CollectionSource &source, const std::string &np_com_id, CollectionSnapshot &snapshot) {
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
    loaded.context.io = source.io;
    loaded.context.vita_fs_path = source.vita_fs_path;
    loaded.context.trophy_progress_output_file_path = "trophy_dat0:/";
    if (np_com_id.size() == 12 && np_com_id[9] == '_') {
        std::copy_n(np_com_id.begin(), 9, loaded.context.comm_id.data);
        loaded.context.comm_id.term = '_';
        loaded.context.comm_id.num = static_cast<uint8_t>((np_com_id[10] - '0') * 10 + (np_com_id[11] - '0'));
    }

    initialize_locked_progress(loaded.context);

    std::vector<uint8_t> progress_file;
    bool legacy_format = false;
    const auto progress_status = load_collection_progress_file(*source.io, source.vita_fs_path,
        source.user_id, np_com_id, progress_file, legacy_format);
    if (progress_status == CollectionProgressStatus::Error)
        return false;
    if (progress_status == CollectionProgressStatus::Missing) {
        LOG_INFO("Trophy progress files missing for {}; showing all trophies as locked", np_com_id);
    } else if (!(legacy_format
                       ? loaded.context.load_legacy_trophy_progress_file(progress_file)
                       : loaded.context.load_trophy_progress_file(progress_file))) {
        LOG_WARN("Failed to parse trophy progress for {}; showing all trophies as locked", np_com_id);
        initialize_locked_progress(loaded.context);
    }

    const auto localized_sfm = fmt::format("TROP_{:0>2d}.SFM", source.lang);
    const fs::path localized_sfm_path = find_conf_file(localized_sfm);
    const fs::path sfm_path = fs::is_regular_file(localized_sfm_path)
        ? localized_sfm_path
        : find_conf_file("TROP.SFM");

    pugi::xml_document doc;
    if (!doc.load_file(sfm_path.c_str())) {
        LOG_ERROR("Failed to parse {}", sfm_path);
        return false;
    }

    const auto root = doc.child("trophyconf");
    loaded.title = root.child("title-name").text().as_string();

    const auto localized_icon = fmt::format("ICON0_{:0>2d}.PNG", source.lang);
    const fs::path localized_icon_path = find_conf_file(localized_icon);
    const fs::path icon_path = fs::is_regular_file(localized_icon_path)
        ? localized_icon_path
        : find_conf_file("ICON0.PNG");
    loaded.icon_path = fs_utils::path_to_utf8(icon_path);

    for (const auto &node : root.children("trophy")) {
        TrophyRecord trophy;
        trophy.id = node.attribute("id").as_int();
        trophy.hidden = node.attribute("hidden").as_string()[0] == 'y';
        trophy.name = node.child("name").text().as_string();
        trophy.detail = node.child("detail").text().as_string();
        trophy.grade = parse_grade(node.attribute("ttype").as_string()[0]);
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
            if (is_valid_grade_index(trophy.grade)) {
                loaded.grade_unlocked[static_cast<size_t>(trophy.grade)]++;
            } else {
                LOG_WARN("Ignoring out-of-range trophy grade {} for trophy {} in {}", trophy.grade, trophy.id, np_com_id);
            }
        }

        loaded.trophies.push_back(std::move(trophy));
    }

    loaded.total = static_cast<int>(loaded.trophies.size());
    snapshot = std::move(loaded);
    return true;
}

} // namespace np::trophy

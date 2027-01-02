// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <io/state.h>
#include <util/fs.h>
#include <util/log.h>
#include <vfs/mounts.h>

#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace np::trophy::detail {

inline bool is_plain_component(std::string_view value) {
    return !value.empty() && value != "." && value != ".."
        && value.find_first_of("\\/:") == std::string_view::npos;
}

class TrophyMount {
public:
    TrophyMount(IOState &io, const std::filesystem::path &directory, std::string mount_point,
        std::string title_id = {})
        : io_(io)
        , progress_lock_(io.trophy_progress_mutex)
        , mount_point_(std::move(mount_point))
        , title_id_(std::move(title_id))
        , previous_mount_(io.device_paths.trophy_relative_mount)
        , previous_title_id_(io.device_paths.trophy_data_title_id) {
        if (mount_point_ != "trophy_dat0:" && mount_point_ != "trophy_sys0:") {
            LOG_ERROR("Unsupported Trophy mount point '{}'", mount_point_);
            return;
        }

        if (mount_point_ == "trophy_dat0:" && title_id_.empty()) {
            LOG_ERROR("Cannot mount Trophy data without a title ID");
            return;
        }
        if (directory.empty()) {
            LOG_ERROR("Cannot mount Trophy data from an invalid directory");
            return;
        }

        const vfs::MountKey key{ vfs::MountType::TrophyData, mount_point_ };
        std::string existing_mount_name;
        {
            std::lock_guard lock(io_.appmeta_mutex);
            const auto existing_mount = io_.virtual_pfs_mounts.find(key);
            if (existing_mount != io_.virtual_pfs_mounts.end())
                existing_mount_name = existing_mount->second;
        }

        if (!existing_mount_name.empty()) {
            std::error_code canonical_error;
            const auto requested_directory = std::filesystem::canonical(directory, canonical_error);
            const auto mounted_directory = io_.mounts.get_directory(existing_mount_name);
            if (canonical_error || !mounted_directory
                || mounted_directory->canonical_source != requested_directory) {
                result_ = 0x80800003;
                LOG_ERROR("Trophy mount '{}' is already bound to another directory (requested '{}')",
                    mount_point_, directory);
                return;
            }
            if (mount_point_ == "trophy_dat0:" && io_.device_paths.trophy_data_title_id != title_id_) {
                result_ = 0x80800003;
                LOG_ERROR("Trophy data mount is already in use for another title");
                return;
            }
            io_.device_paths.trophy_relative_mount = mount_point_;
            result_ = 0;
            return;
        }

        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            LOG_ERROR("Cannot prepare Trophy directory '{}': {}", directory, error.message());
            result_ = -1;
            return;
        }

        result_ = vfs::mount_trophy_data(io_, directory, mount_point_);
        if (result_ != 0) {
            LOG_ERROR("Cannot mount Trophy directory '{}' at '{}' (error {})", directory, mount_point_, result_);
            return;
        }

        owns_mount_ = true;
        io_.device_paths.trophy_relative_mount = mount_point_;
        if (mount_point_ == "trophy_dat0:")
            io_.device_paths.trophy_data_title_id = title_id_;
    }

    ~TrophyMount() {
        if (owns_mount_ && !vfs::unmount_trophy_data(io_, mount_point_))
            LOG_ERROR("Cannot unmount temporary Trophy mount '{}'", mount_point_);
        io_.device_paths.trophy_relative_mount = previous_mount_;
        io_.device_paths.trophy_data_title_id = previous_title_id_;
    }

    explicit operator bool() const { return result_ == 0; }
    int result() const { return result_; }

private:
    IOState &io_;
    std::unique_lock<std::recursive_mutex> progress_lock_;
    std::string mount_point_;
    std::string title_id_;
    std::string previous_mount_;
    std::string previous_title_id_;
    int result_ = -1;
    bool owns_mount_ = false;
};

inline std::filesystem::path trophy_title_data_directory(const std::filesystem::path &vita_fs_path,
    const std::string &user_id, const std::string &title_id) {
    if (!is_plain_component(user_id) || !is_plain_component(title_id))
        return {};
    return vita_fs_path / "ur0" / "user" / fs_utils::utf8_to_path(user_id) / "trophy" / "data"
        / fs_utils::utf8_to_path(title_id);
}

inline std::filesystem::path trophy_system_data_directory(const std::filesystem::path &vita_fs_path,
    const std::string &user_id) {
    if (!is_plain_component(user_id))
        return {};
    return vita_fs_path / "ur0" / "user" / fs_utils::utf8_to_path(user_id) / "trophy" / "data" / "sce_trop";
}

} // namespace np::trophy::detail

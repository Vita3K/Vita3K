// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <pfsmgr/mounts.h>

struct IOState;
struct SavedataAccess;

namespace vfs {

enum class MountType {
    GameData,
    GameDataBase,
    GameDataPatch,
    AppMeta,
    AppData,
    ThemeData,
    AddCont,
    AddContRoot,
    SaveData,
    TrophySource,
    TrophyData
};

struct MountKey {
    MountType type;
    std::string id;

    auto operator<=>(const MountKey &) const = default;
};

inline const MountKey application_game_data_base_key{ MountType::GameDataBase, "application" };
inline const MountKey application_game_data_patch_key{ MountType::GameDataPatch, "application" };
inline const MountKey addcont_root_key{ MountType::AddContRoot, "root" };

struct MountedDirectory {
    std::filesystem::path source;
    std::filesystem::path canonical_source;
    std::filesystem::path patch;
    std::filesystem::path canonical_patch;
    pfsmgr::MountedLayers layers;
    pfsmgr::Mode mode;
    pfsmgr::Mode patch_mode;
    std::shared_ptr<void> lease;
};

class Mounts {
public:
    bool mount_directory(const std::string &name, const std::filesystem::path &base,
        const std::filesystem::path &patch, const std::filesystem::path &license_directory,
        const std::string &title_id, pfsmgr::Mode mode, const std::string &content_id = {}, bool track_open_handles = false,
        const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt, bool patch_is_host_directory = false);
    bool mount_savedata_directory(const std::string &name, const std::filesystem::path &base,
        const std::optional<std::array<uint8_t, 16>> &key = std::nullopt);
    bool refresh_savedata_directory(const std::string &name);
    std::optional<MountedDirectory> get_directory(const std::string &name) const;
    bool unmount_directory(const std::string &name, bool require_idle = false);
    bool split_patch(const std::string &base_name, const std::string &patch_name);
    std::shared_ptr<const pfsmgr::Layer> get(pfsmgr::MountId id) const;
    void unmount(pfsmgr::MountedLayers layers);
    void clear(std::int32_t process_id);
    size_t size() const;

private:
    mutable std::mutex mutex_;
    pfsmgr::Volumes volumes_;
    std::unordered_map<std::string, MountedDirectory> directories_;
};

struct ResolvedMountLayer {
    std::shared_ptr<const pfsmgr::Layer> layer;
    std::filesystem::path relative;
    std::shared_ptr<void> lease;
};

bool is_mount_path(std::string_view path);
bool is_trophy_mount(std::string_view name);
std::string allocate_mount_name(std::string_view prefix);
bool is_mount_name(const std::string &name, std::string_view prefix);
bool is_app_data_mount(IOState &io, std::string_view path);
std::string resolve_mount_alias(const IOState &io, const std::string &key);
std::string mounted_path_key(const IOState &io, const std::string &path);
std::vector<std::filesystem::path> resolve_mount_paths(IOState &io, const char *path,
    bool allow_missing_savedata_leaf = false, bool allow_missing_writable_leaf = false,
    const std::function<std::filesystem::path(const std::filesystem::path &)> &find_host_path = {});
std::filesystem::path resolve_mount_path(IOState &io, const char *path,
    bool allow_missing_savedata_leaf = false, bool allow_missing_writable_leaf = false,
    const std::function<std::filesystem::path(const std::filesystem::path &)> &find_host_path = {});
bool path_is_tracked(IOState &io, const std::string &path);
std::optional<ResolvedMountLayer> resolve_mount_layer(IOState &io, const char *path, const std::filesystem::path &host);
bool protected_mount_relative_path(IOState &io, std::string_view path, std::filesystem::path &relative,
    std::shared_ptr<SavedataAccess> &access);
bool overlaps_savedata_path(IOState &io, const std::filesystem::path &path);

bool mount_readonly_appmeta(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &title_id, std::string &mount_point);
bool mount_writable_appmeta(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &title_id, std::string &mount_point);
bool unmount_appmeta(IOState &io, const std::string &mount_point);
int mount_app_data(IOState &io, const std::filesystem::path &directory, const std::string &title_id,
    const std::string &fixed_mount_point, std::string &mount_point);
// The caller holds io.appmeta_mutex across lookup and alias publication.
int mount_app_data_alias_locked(IOState &io, const std::filesystem::path &directory, const std::string &title_id,
    std::string &mount_point);
bool unmount_app_data(IOState &io, const std::string &mount_point);
int mount_trophy_data(IOState &io, const std::filesystem::path &directory, const std::string &mount_point,
    const std::string &title_id = {}, const std::filesystem::path &patch_root = {}, const std::filesystem::path &license_root = {},
    const std::filesystem::path &license_file = {}, const std::string &content_id = {},
    const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt);
bool unmount_trophy_data(IOState &io, const std::string &mount_point);
int mount_additional_savedata(IOState &io, const std::filesystem::path &directory);
int unmount_additional_savedata(IOState &io);
bool mount_readonly_game_data(IOState &io, const std::filesystem::path &app_path, const std::string &title_id,
    bool require_patch, std::string &mount_point, const std::filesystem::path &patch_path = {},
    const std::filesystem::path &license_file = {},
    const std::string &content_id = {}, const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt,
    bool use_default_patch = true);
bool unmount_game_data(IOState &io, const std::string &mount_point);
bool copy_appmeta(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &title_id,
    const std::filesystem::path &destination, const std::filesystem::path &existing_appmeta, bool require_patch,
    std::vector<uint8_t> *self_header = nullptr);
bool read_update_history(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &app_path,
    const std::string &title_id, int language, std::vector<uint8_t> &xml);
bool read_manual_pages(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &app_path,
    const std::string &title_id, int language, const char *export_name, const std::function<bool(const std::vector<uint8_t> &, unsigned int)> &consume_page);
bool mount_application_game_data(IOState &io, const std::filesystem::path &app_path,
    const std::filesystem::path &license_file = {}, const std::string &content_id = {},
    const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt);
int mount_addcont(IOState &io, const std::filesystem::path &vita_fs_path, const std::string &mount_point, const std::string &entitlement);
int unmount_addcont(IOState &io, const std::string &mount_point, const std::string &entitlement);
bool mount_theme_data(IOState &io, const std::filesystem::path &directory, std::string &mount_point, bool &is_protected,
    const std::filesystem::path &license_file = {}, const std::string &content_id = {});
std::optional<std::filesystem::path> theme_directory_path(const std::filesystem::path &vita_fs_path, const std::string &content_id);
std::optional<std::filesystem::path> find_theme_license(const std::filesystem::path &vita_fs_path, const std::string &content_id);
bool unmount_theme_data(IOState &io, const std::string &mount_point);
bool copy_theme_data(IOState &io, const std::filesystem::path &vita_fs_path,
    const std::filesystem::path &directory, const std::filesystem::path &destination);
void clear_all_mounts(IOState &io, std::int32_t process_id);
} // namespace vfs

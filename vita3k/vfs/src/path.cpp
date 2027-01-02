// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <io/state.h>
#include <pfsmgr/functions.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <vfs/mounts.h>

#include <algorithm>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

namespace vfs {

bool is_trophy_mount(std::string_view name) {
    return name == "trophy_src0:" || name == "trophy_sys0:" || name == "trophy_dat0:" || name == "trophy_dbk0:";
}

bool is_mount_path(std::string_view path) {
    const auto colon = path.find(':');
    const auto name = path.substr(0, colon == std::string_view::npos ? path.size() : colon + 1);
    return is_trophy_mount(name)
        || (colon == 14 && (path.starts_with("ad") || path.starts_with("gp") || path.starts_with("tm")))
        || (colon == 16 && path.starts_with("PD"));
}

static std::optional<MountKey> protected_mount_key(std::string_view name) {
    if (name == "savedata0:" || name == "savedata1:")
        return MountKey{ MountType::SaveData, std::string(name) };
    if (name == "trophy_dat0:")
        return MountKey{ MountType::TrophyData, "trophy_dat0:" };
    return std::nullopt;
}

static std::shared_ptr<SavedataAccess> protected_access_for_mount(const IOState &io, std::string_view name) {
    if (const auto key = protected_mount_key(name)) {
        const auto access = io.protected_pfs_accesses.find(*key);
        if (access != io.protected_pfs_accesses.end())
            return access->second;
    }
    for (const auto &[key, mount_name] : io.virtual_pfs_mounts) {
        if (mount_name != name)
            continue;
        const auto access = io.protected_pfs_accesses.find(key);
        if (access != io.protected_pfs_accesses.end())
            return access->second;
    }
    return {};
}

bool is_app_data_mount(IOState &io, std::string_view path) {
    const auto colon = path.find(':');
    if (colon == std::string_view::npos)
        return false;
    const std::string name(path.substr(0, colon + 1));
    const bool is_alias = is_mount_name(name, "ad");
    const bool is_pfs_name = is_mount_name(name, "PD");
    if (!is_alias && !is_pfs_name)
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    if (is_alias)
        return io.virtual_pfs_mounts.contains({ MountType::AppData, name });
    for (const auto &[key, pfs_name] : io.virtual_pfs_mounts) {
        if (key.type == MountType::AppData && pfs_name == name)
            return true;
    }
    return false;
}

std::string resolve_mount_alias(const IOState &io, const std::string &key) {
    std::optional<MountType> type;
    if (key == "savedata0:" || key == "savedata1:")
        type = MountType::SaveData;
    else if (is_mount_name(key, "ad") || is_mount_name(key, "PD")) {
        const auto app_data = io.virtual_pfs_mounts.find({ MountType::AppData, key });
        if (app_data != io.virtual_pfs_mounts.end())
            return app_data->second;
        type = MountType::AppMeta;
    } else if (is_mount_name(key, "gp"))
        type = MountType::GameData;
    else if (is_mount_name(key, "tm"))
        type = MountType::ThemeData;
    else if (is_trophy_mount(key))
        type = key == "trophy_src0:" ? MountType::TrophySource : MountType::TrophyData;
    if (type) {
        const auto alias = io.virtual_pfs_mounts.find({ *type, key });
        if (alias != io.virtual_pfs_mounts.end())
            return alias->second;
    }
    return key;
}

std::string mounted_path_key(const IOState &io, const std::string &path) {
    const auto colon = path.find(':');
    if (colon == std::string::npos)
        return {};
    auto key = path.substr(0, colon + 1);
    const auto addcont_root = io.virtual_pfs_mounts.find(addcont_root_key);
    if (addcont_root != io.virtual_pfs_mounts.end() && key == addcont_root->second && path.size() > colon + 2 && path[colon + 1] == '/') {
        const auto end = path.find('/', colon + 2);
        key = path.substr(0, end);
    }
    return resolve_mount_alias(io, key);
}

std::vector<fs::path> resolve_mount_paths(IOState &io, const char *path, bool allow_missing_savedata_leaf,
    bool allow_missing_writable_leaf, const std::function<fs::path(const fs::path &)> &find_host_path) {
    const std::string input(path);
    const auto colon = input.find(':');
    if (colon == std::string::npos)
        return {};
    const auto name = input.substr(0, colon + 1);
    if (!is_mount_name(name, "ad") && !is_mount_name(name, "gp") && !is_mount_name(name, "tm")
        && !is_mount_name(name, "PD") && !is_trophy_mount(name))
        return {};
    std::lock_guard lock(io.appmeta_mutex);
    const bool app_data = io.virtual_pfs_mounts.contains({ MountType::AppData, name });
    const auto key = mounted_path_key(io, input);
    const auto protected_access = protected_access_for_mount(io, key);
    if (protected_access && protected_access->needs_recovery.load()) {
        LOG_ERROR("Protected PFS requires recovery before access");
        return {};
    }
    const auto addcont_root = io.virtual_pfs_mounts.find(addcont_root_key);
    const auto relative_start = addcont_root != io.virtual_pfs_mounts.end() && key.starts_with(addcont_root->second) ? key.size() : colon + 1;
    auto relative = input.substr(relative_start);
    if (relative.find_first_of("\\:") != std::string::npos)
        return {};
    if (!relative.empty() && relative.front() == '/')
        relative.erase(0, 1);
    if (!relative.empty() && relative.front() == '/')
        return {};
    if (!relative.empty() && relative.back() == '/')
        relative.pop_back();
    if (relative.find("//") != std::string::npos)
        return {};
    const auto mounted = io.mounts.get_directory(key);
    if (!mounted)
        return {};
    const auto &mount = *mounted;
    std::error_code ec;
    if (!fs_utils::is_plain_component(mount.source.parent_path().parent_path()) || !fs_utils::is_plain_component(mount.source.parent_path())
        || !fs_utils::is_plain_component(mount.source) || fs::canonical(mount.source, ec) != mount.canonical_source || ec)
        return {};
    if (!mount.patch.empty() && (!fs_utils::is_plain_component(mount.patch.parent_path()) || !fs_utils::is_plain_component(mount.patch) || fs::canonical(mount.patch, ec) != mount.canonical_patch || ec))
        return {};
    std::vector<fs::path> results;
    for (const auto &[root, id] : { std::pair{ mount.patch, mount.layers.patch }, std::pair{ mount.source, mount.layers.base } }) {
        if (root.empty())
            continue;
        const auto layer = io.mounts.get(id);
        if (id != pfsmgr::no_mount && !layer) {
            LOG_ERROR("Missing mounted layer for '{}'", path);
            return {};
        }
        try {
            if (layer && !relative.empty()) {
                const auto relative_path = fs_utils::utf8_to_path(relative);
                if (!layer->find(relative_path)) {
                    const bool writable_mode20_app_data = app_data && allow_missing_writable_leaf
                        && layer->mode() == pfsmgr::Mode::Mode20;
                    if (!writable_mode20_app_data) {
                        if (!allow_missing_savedata_leaf || !protected_access || layer->mode() != pfsmgr::Mode::Mode5)
                            continue;
                        const auto parent = relative_path.parent_path();
                        if (!parent.empty()) {
                            const auto *parent_entry = layer->find(parent);
                            if (!parent_entry || !(parent_entry->attributes & 0x8000))
                                continue;
                        }
                        results.push_back(layer->savedata_host_path(parent) / relative_path.filename());
                        break;
                    }
                }
            }
            if (layer && layer->mode() == pfsmgr::Mode::Mode5) {
                results.push_back(layer->savedata_host_path(fs_utils::utf8_to_path(relative)));
                break;
            }
        } catch (const std::runtime_error &error) {
            LOG_ERROR("Cannot resolve mounted path '{}': {}", path, error.what());
            return {};
        }
        auto result = root;
        const auto relative_path = fs_utils::utf8_to_path(relative);
        const auto expected_leaf = root / relative_path;
        bool missing = false;
        for (const auto &part : relative_path) {
            const auto component = fs_utils::path_to_utf8(part);
            if (component.empty() || component == "." || component == ".." || component.back() == '.' || component.back() == ' '
                || std::any_of(component.begin(), component.end(), [](unsigned char c) { return c < 0x20; }))
                return {};
            result /= part;
            auto status = fs::symlink_status(result, ec);
            if (!layer && io.case_isens_find_enabled && (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) && find_host_path) {
                ec.clear();
                result = find_host_path(result);
                status = fs::symlink_status(result, ec);
            }
            if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) {
                ec.clear();
                missing = true;
                break;
            }
            if (ec || !fs_utils::is_plain_component(result))
                return {};
        }
        const bool unprotected_app_data_layer = app_data && layer && layer->mode() == pfsmgr::Mode::Mode20;
        if (missing && (is_trophy_mount(name) || app_data) && allow_missing_writable_leaf
            && (!layer || unprotected_app_data_layer) && result == expected_leaf) {
            const auto parent = result.parent_path();
            ec.clear();
            if (fs::is_directory(parent, ec) && !ec && fs_utils::is_plain_component(parent)) {
                results.push_back(result);
                break;
            }
            if (ec) {
                LOG_ERROR("Cannot inspect mounted directory '{}': {}", parent, ec.message());
                return {};
            }
        }
        if (missing && layer)
            return {};
        if (!missing) {
            results.push_back(result);
            if (!fs::is_directory(result, ec) || ec)
                break;
        }
    }
    return results;
}

fs::path resolve_mount_path(IOState &io, const char *path, bool allow_missing_savedata_leaf, bool allow_missing_writable_leaf,
    const std::function<fs::path(const fs::path &)> &find_host_path) {
    const auto paths = resolve_mount_paths(io, path, allow_missing_savedata_leaf, allow_missing_writable_leaf, find_host_path);
    return paths.empty() ? fs::path{} : paths.front();
}

bool path_is_tracked(IOState &io, const std::string &path) {
    const auto colon = path.find(':');
    if (colon == std::string::npos || (!is_mount_name(path.substr(0, colon + 1), "gp") && !is_mount_name(path.substr(0, colon + 1), "tm") && !is_mount_name(path.substr(0, colon + 1), "PD")))
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    const auto key = mounted_path_key(io, path);
    const auto addcont_root = io.virtual_pfs_mounts.find(addcont_root_key);
    const auto relative_start = addcont_root != io.virtual_pfs_mounts.end() && key.starts_with(addcont_root->second) ? key.size() : colon + 1;
    auto relative = path.substr(relative_start);
    if (!relative.empty() && relative.front() == '/')
        relative.erase(0, 1);
    if (relative.empty())
        return false;
    const auto mount = io.mounts.get_directory(key);
    if (!mount || mount->layers.base == pfsmgr::no_mount)
        return false;
    const auto layer = io.mounts.get(mount->layers.base);
    if (!layer) {
        LOG_ERROR("Missing mounted layer for '{}'", path);
        return true;
    }
    try {
        return layer->find(fs_utils::utf8_to_path(relative)) != nullptr;
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot inspect mounted path '{}': {}", path, error.what());
        return true;
    }
}

std::optional<ResolvedMountLayer> resolve_mount_layer(IOState &io, const char *path, const fs::path &host) {
    const std::string input(path);
    const auto colon = input.find(':');
    if (colon == std::string::npos)
        return ResolvedMountLayer{};
    const auto name = input.substr(0, colon + 1);
    if (!is_mount_name(name, "ad") && !is_mount_name(name, "gp") && !is_mount_name(name, "tm")
        && !is_mount_name(name, "PD") && !is_trophy_mount(name))
        return ResolvedMountLayer{};
    std::lock_guard lock(io.appmeta_mutex);
    const auto mounted = io.mounts.get_directory(mounted_path_key(io, input));
    if (!mounted)
        return {};
    const auto &mount = *mounted;
    auto id = mount.layers.base;
    auto relative = host.lexically_relative(mount.source);
    if (!mount.patch.empty()) {
        const auto patch_relative = host.lexically_relative(mount.patch);
        if (!patch_relative.empty() && *patch_relative.begin() != "..") {
            id = mount.layers.patch;
            relative = patch_relative;
        }
    }
    const auto layer = io.mounts.get(id);
    if (id != pfsmgr::no_mount && !layer) {
        LOG_ERROR("Missing mounted layer for '{}'", path);
        return {};
    }
    return ResolvedMountLayer{ layer, relative, mount.lease };
}

bool protected_mount_relative_path(IOState &io, std::string_view path, fs::path &relative,
    std::shared_ptr<SavedataAccess> &access) {
    const auto colon = path.find(':');
    if (colon == std::string_view::npos)
        return false;

    {
        std::lock_guard lock(io.appmeta_mutex);
        const auto key = resolve_mount_alias(io, std::string(path.substr(0, colon + 1)));
        access = protected_access_for_mount(io, key);
        if (!access)
            return false;
    }

    auto relative_path = path.substr(colon + 1);
    while (!relative_path.empty() && (relative_path.front() == '/' || relative_path.front() == '\\'))
        relative_path.remove_prefix(1);
    while (!relative_path.empty() && (relative_path.back() == '/' || relative_path.back() == '\\'))
        relative_path.remove_suffix(1);
    if (relative_path.empty() || relative_path.find_first_of("\\:") != std::string_view::npos)
        return false;

    relative = fs_utils::utf8_to_path(std::string(relative_path));
    return true;
}

bool overlaps_savedata_path(IOState &io, const fs::path &path) {
    std::lock_guard lock(io.appmeta_mutex);
    const auto savedata0 = io.virtual_pfs_mounts.find({ MountType::SaveData, "savedata0:" });
    const auto savedata1 = io.virtual_pfs_mounts.find({ MountType::SaveData, "savedata1:" });
    if (savedata0 == io.virtual_pfs_mounts.end() && savedata1 == io.virtual_pfs_mounts.end())
        return false;

    std::error_code error;
    const auto target = fs::weakly_canonical(path, error);
    if (error || target.empty()) {
        LOG_ERROR("Cannot check protected savedata path '{}': {}", path, error.message());
        return true;
    }
    for (const auto &alias : { savedata0, savedata1 }) {
        if (alias == io.virtual_pfs_mounts.end())
            continue;
        const auto mount = io.mounts.get_directory(alias->second);
        if (!mount) {
            LOG_ERROR("Missing protected savedata mount '{}'", alias->first.id);
            return true;
        }
        auto root_part = mount->canonical_source.begin();
        auto target_part = target.begin();
        while (root_part != mount->canonical_source.end() && target_part != target.end()) {
#ifdef _WIN32
            if (string_utils::tolower(fs_utils::path_to_utf8(*root_part)) != string_utils::tolower(fs_utils::path_to_utf8(*target_part)))
#else
            if (*root_part != *target_part)
#endif
                break;
            ++root_part;
            ++target_part;
        }
        if (root_part == mount->canonical_source.end())
            return true;
    }
    return false;
}

} // namespace vfs

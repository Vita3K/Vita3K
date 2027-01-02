// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <io/vfs.h>
#include <kernel/types.h>
#include <pfsmgr/functions.h>
#include <pfsmgr/mounts.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <vfs/mounts.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <unordered_set>
#include <utility>

namespace vfs {

using namespace pfsmgr;

using fs_utils::is_plain_component;
constexpr int ADDCONT_ALREADY_OPEN = static_cast<int>(0x80010078u);

static std::optional<fs::path> find_readdcont_source(const fs::path &vita_fs_path, const std::string &title_id, const std::string &entitlement) {
    if (title_id.empty() || title_id == "." || title_id == ".."
        || title_id.find_first_of("\\/:") != std::string::npos)
        return std::nullopt;
    static constexpr std::array<const char *, 5> devices{ "ux0", "uma0", "imc0", "grw0", "xmc0" };
    for (const auto *device : devices) {
        const auto device_root = vita_fs_path / device;
        const auto readdcont_root = device_root / "reAddcont";
        const auto title_root = readdcont_root / title_id;
        const auto source = title_root / entitlement;
        if (!is_plain_component(device_root) || !is_plain_component(readdcont_root) || !is_plain_component(title_root)
            || !is_plain_component(source))
            continue;
        std::error_code ec;
        if (fs::is_directory(source, ec) && !ec)
            return source;
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            LOG_WARN("Cannot inspect reAddcont DLC directory '{}': {}", source, ec.message());
    }
    return std::nullopt;
}

std::string allocate_mount_name(std::string_view prefix) {
    static std::mutex mutex;
    static std::unordered_set<std::string> allocated;
    std::lock_guard lock(mutex);
    try {
        std::random_device random;
        std::uniform_int_distribution<uint64_t> distribution(1, (prefix == "gp" || prefix == "tm") ? 0xfffffffffffULL : 0xffffffffffffULL);
        for (int attempt = 0; attempt < 64; ++attempt) {
            const auto id = static_cast<unsigned long long>(distribution(random));
            char name[20];
            if (prefix == "gp" || prefix == "tm")
                std::snprintf(name, sizeof(name), "%.*s%011llxd:", static_cast<int>(prefix.size()), prefix.data(), id);
            else if (prefix == "ad")
                std::snprintf(name, sizeof(name), "ad%012llx:", id);
            else
                std::snprintf(name, sizeof(name), "PD%012llxd0:", id);
            if (allocated.emplace(name).second)
                return name;
        }
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot allocate mount name: {}", error.what());
        return {};
    }
    LOG_ERROR("Cannot allocate unique mount name for '{}'", prefix);
    return {};
}

bool is_mount_name(const std::string &name, std::string_view prefix) {
    const bool pfs = prefix == "PD";
    if (name.size() != (pfs ? 17 : 15) || !name.starts_with(prefix) || name.back() != ':')
        return false;
    if (((prefix == "gp" || prefix == "tm") && name[13] != 'd') || (pfs && (name[14] != 'd' || name[15] != '0')))
        return false;
    const auto hex_end = name.end() - (pfs ? 3 : (prefix == "gp" || prefix == "tm") ? 2
                                                                                    : 1);
    return std::all_of(name.begin() + 2, hex_end, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

static bool theme_directory_components(const std::string &directory_id, std::string &title_id, std::string &suffix) {
    const auto is_alphanumeric = [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    };
    const bool compact = directory_id.size() == 26 && directory_id[9] == '-'
        && std::all_of(directory_id.begin(), directory_id.begin() + 9, is_alphanumeric)
        && std::all_of(directory_id.begin() + 10, directory_id.end(), is_alphanumeric);
    if (!compact)
        return false;
    title_id = directory_id.substr(0, 9);
    suffix = directory_id.substr(10);
    return true;
}

std::optional<fs::path> theme_directory_path(const fs::path &vita_fs_path, const std::string &content_id) {
    const auto is_alphanumeric = [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    };
    if (content_id.size() != 26 || content_id[9] != '-'
        || !std::all_of(content_id.begin(), content_id.begin() + 9, is_alphanumeric)
        || !std::all_of(content_id.begin() + 10, content_id.end(), is_alphanumeric))
        return std::nullopt;
    const auto themes = vita_fs_path / "ux0" / "theme";
    const auto compact_directory = themes / fs_utils::utf8_to_path(content_id);
    std::error_code error;
    if (fs::is_directory(compact_directory, error))
        return compact_directory;
    if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory) {
        LOG_ERROR("Cannot inspect theme directory '{}': {}", compact_directory, error.message());
        return std::nullopt;
    }
    return std::nullopt;
}

static bool theme_license_matches(const fs::path &path, const std::string &theme_id) {
    if (path.extension() != ".rif")
        return false;
    std::ifstream license(path, std::ios::binary);
    std::array<char, 0x30> content_id{};
    if (!license.seekg(0x10) || !license.read(content_id.data(), content_id.size()))
        return false;
    const auto end = std::find(content_id.begin(), content_id.end(), '\0');
    const std::string content(content_id.begin(), end);
    return content.size() == 36 && content[6] == '-' && content[16] == '_' && content[19] == '-'
        && content.substr(7, 9) + "-" + content.substr(20) == theme_id;
}

static std::optional<fs::path> find_theme_license_in_directory(const fs::path &directory, const std::string &theme_id) {
    std::error_code error;
    fs::directory_iterator entry(directory, error), end;
    if (error == std::errc::no_such_file_or_directory)
        return std::nullopt;
    if (error) {
        LOG_ERROR("Cannot enumerate theme licenses '{}': {}", directory, error.message());
        return std::nullopt;
    }
    while (entry != end) {
        std::error_code status_error;
        const auto status = entry->symlink_status(status_error);
        if (status_error) {
            LOG_ERROR("Cannot inspect theme license '{}': {}", entry->path(), status_error.message());
            return std::nullopt;
        }
        if (fs::is_regular_file(status) && theme_license_matches(entry->path(), theme_id))
            return entry->path();
        entry.increment(error);
        if (error) {
            LOG_ERROR("Cannot scan theme licenses '{}': {}", directory, error.message());
            return std::nullopt;
        }
    }
    return std::nullopt;
}

static std::optional<fs::path> find_theme_license_for_directory(const fs::path &root, const std::string &directory_id) {
    std::string title_id;
    std::string theme_identifier;
    if (!theme_directory_components(directory_id, title_id, theme_identifier))
        return std::nullopt;
    const auto theme_content_id = title_id + "-" + theme_identifier;
    const auto license_directory = root / "license" / "theme" / fs_utils::utf8_to_path(directory_id);
    return find_theme_license_in_directory(license_directory, theme_content_id);
}

std::optional<fs::path> find_theme_license(const fs::path &vita_fs_path, const std::string &content_id) {
    std::string title_id;
    std::string theme_identifier;
    if (!theme_directory_components(content_id, title_id, theme_identifier))
        return std::nullopt;
    return find_theme_license_for_directory(vita_fs_path / "ux0", content_id);
}

bool mount_theme_data(IOState &io, const fs::path &directory, std::string &mount_point, bool &is_protected,
    const fs::path &license_file, const std::string &content_id) {
    mount_point.clear();
    is_protected = false;
    const auto directory_id = fs_utils::path_to_utf8(directory.filename());
    const auto mount_content_id = content_id.empty() ? directory_id : content_id;
    std::error_code error;
    if (!is_plain_component(directory.parent_path().parent_path()) || !is_plain_component(directory.parent_path())
        || !is_plain_component(directory) || !fs::is_directory(directory, error) || error) {
        LOG_ERROR("Invalid theme directory '{}'", directory);
        return false;
    }
    try {
        if (!has_databases(directory, is_protected))
            return false;
        std::string theme_title_id;
        std::string theme_suffix;
        const bool valid_theme_directory = theme_directory_components(mount_content_id, theme_title_id, theme_suffix);
        if (is_protected && !valid_theme_directory) {
            LOG_ERROR("Invalid protected theme content ID '{}'", mount_content_id);
            return false;
        }
        const auto title_id = is_protected ? theme_title_id : std::string{};
        auto license_path = license_file;
        if (license_path.empty() && valid_theme_directory && content_id.empty()) {
            const auto installed_license = find_theme_license_for_directory(directory.parent_path().parent_path(), directory_id);
            if (installed_license) {
                license_path = *installed_license;
                LOG_INFO("Using installed theme license '{}'", license_path);
            }
        }
        if (license_path.empty() && valid_theme_directory && content_id.empty())
            license_path = directory.parent_path().parent_path() / "license" / "theme" / fs_utils::utf8_to_path(directory_id);
        auto alias = allocate_mount_name("tm");
        const auto pfs_name = allocate_mount_name("PD");
        if (alias.empty() || pfs_name.empty())
            return false;
        std::lock_guard lock(io.appmeta_mutex);
        if (!io.mounts.mount_directory(pfs_name, directory, {}, license_path,
                title_id, Mode::ThemeData))
            return false;
        try {
            if (!io.virtual_pfs_mounts.emplace(MountKey{ MountType::ThemeData, alias }, pfs_name).second) {
                if (!io.mounts.unmount_directory(pfs_name))
                    LOG_ERROR("Cannot roll back theme pseudo-drive '{}'", pfs_name);
                LOG_ERROR("Duplicate theme mount alias '{}'", alias);
                return false;
            }
        } catch (const std::exception &error) {
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot roll back theme pseudo-drive '{}'", pfs_name);
            LOG_ERROR("Cannot publish theme mount '{}': {}", alias, error.what());
            return false;
        }
        mount_point = std::move(alias);
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot mount theme '{}': {}", directory, error.what());
        return false;
    }
}

bool unmount_theme_data(IOState &io, const std::string &mount_point) {
    std::lock_guard lock(io.appmeta_mutex);
    const auto alias = io.virtual_pfs_mounts.find({ MountType::ThemeData, mount_point });
    if (alias == io.virtual_pfs_mounts.end())
        return false;
    if (!io.mounts.unmount_directory(alias->second)) {
        LOG_ERROR("Missing theme pseudo-drive for '{}'", mount_point);
        return false;
    }
    io.virtual_pfs_mounts.erase(alias);
    return true;
}

static const char *mount_type_name(MountType type) {
    switch (type) {
    case MountType::GameData: return "game-data";
    case MountType::GameDataBase: return "game-data-base";
    case MountType::GameDataPatch: return "game-data-patch";
    case MountType::AppMeta: return "appmeta";
    case MountType::AppData: return "app-data";
    case MountType::ThemeData: return "theme-data";
    case MountType::AddCont: return "addcont";
    case MountType::AddContRoot: return "addcont-root";
    case MountType::SaveData: return "savedata";
    case MountType::TrophySource: return "trophy-source";
    case MountType::TrophyData: return "trophy-data";
    }
    return "unknown";
}

void clear_all_mounts(IOState &io, std::int32_t process_id) {
    {
        std::lock_guard lock(io.fd_mutex);
        io.std_files.clear();
        io.dir_entries.clear();
        if (io.std_files.empty() && io.dir_entries.empty())
            io.next_fd = 1;
    }
    std::lock_guard lock(io.appmeta_mutex);
    for (const auto &[key, pfs_name] : io.virtual_pfs_mounts) {
        LOG_INFO("Process {} deinit removing {} mount alias '{}' backed by '{}'", process_id,
            mount_type_name(key.type), key.id, pfs_name);
    }
    io.virtual_pfs_mounts.clear();
    io.device_paths.trophy_relative_mount.clear();
    io.device_paths.trophy_data_title_id.clear();
    io.device_paths.trophy_source_process_id.reset();
    io.device_paths.trophy_source_title_id.clear();
    io.device_paths.trophy_source_title_name.clear();
    io.protected_pfs_accesses.clear();
    io.mounts.clear(process_id);
    LOG_INFO("Process {} deinit completed clearing IO and VFS mounts", process_id);
}

int mount_addcont(IOState &io, const fs::path &vita_fs_path, const std::string &mount_point, const std::string &entitlement) {
    if (mount_point != "addcont0:") {
        LOG_WARN("Unsupported additional content mount point '{}'", mount_point);
        return SCE_ERROR_ERRNO_EOPNOTSUPP;
    }
    const auto valid_id = [](const std::string &id, size_t length) {
        return id.size() == length && std::all_of(id.begin(), id.end(), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        });
    };
    if (!valid_id(io.addcont, 9) || !valid_id(entitlement, 16))
        return SCE_ERROR_ERRNO_EINVAL;
    std::lock_guard lock(io.appmeta_mutex);
    if (io.virtual_pfs_mounts.contains({ MountType::AddCont, entitlement }))
        return ADDCONT_ALREADY_OPEN;
    const auto ux0 = vita_fs_path / "ux0";
    const auto parent = ux0 / "addcont" / io.addcont;
    const auto official_source = parent / entitlement;
    std::error_code ec;
    bool has_official_source = false;
    if (is_plain_component(ux0) && is_plain_component(ux0 / "addcont") && is_plain_component(parent)
        && is_plain_component(official_source))
        has_official_source = fs::is_directory(official_source, ec) && !ec;
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        return SCE_ERROR_ERRNO_EIO;
    ec.clear();
    const auto readdcont_source = find_readdcont_source(vita_fs_path, io.title_id, entitlement);
    if (!has_official_source && !readdcont_source)
        return SCE_ERROR_ERRNO_ENOENT;
    const auto source = has_official_source ? official_source : *readdcont_source;
    const auto patch = has_official_source && readdcont_source ? *readdcont_source : fs::path{};
    const auto canonical_source = fs::canonical(source, ec);
    if (ec)
        return SCE_ERROR_ERRNO_EIO;
    if (!patch.empty()) {
        const auto canonical_patch = fs::canonical(patch, ec);
        if (ec)
            return SCE_ERROR_ERRNO_EIO;
    }
    auto root_alias = io.virtual_pfs_mounts.find(addcont_root_key);
    if (root_alias == io.virtual_pfs_mounts.end()) {
        const auto root_name = allocate_mount_name("PD");
        if (root_name.empty())
            return SCE_ERROR_ERRNO_ENOSPC;
        try {
            root_alias = io.virtual_pfs_mounts.emplace(addcont_root_key, root_name).first;
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot register additional content mount root: {}", error.what());
            return SCE_ERROR_ERRNO_EIO;
        }
    }
    const auto name = root_alias->second + "/" + entitlement;
    try {
        const auto mode = has_official_source ? Mode::AcidDirectory : Mode::Mode20;
        const auto license_directory = has_official_source ? ux0 / "license" / "addcont" / io.addcont / entitlement : fs::path{};
        if (!io.mounts.mount_directory(name, source, patch, license_directory, io.addcont, mode, {}, true, std::nullopt, !patch.empty()))
            return SCE_ERROR_ERRNO_EIO;
        try {
            if (!io.virtual_pfs_mounts.emplace(MountKey{ MountType::AddCont, entitlement }, name).second) {
                if (!io.mounts.unmount_directory(name))
                    LOG_ERROR("Cannot roll back additional content pseudo-drive '{}'", name);
                LOG_ERROR("Duplicate additional content mount alias '{}'", entitlement);
                return SCE_ERROR_ERRNO_EIO;
            }
        } catch (const std::exception &error) {
            if (!io.mounts.unmount_directory(name))
                LOG_ERROR("Cannot roll back additional content pseudo-drive '{}'", name);
            LOG_ERROR("Cannot publish additional content mount '{}': {}", entitlement, error.what());
            return SCE_ERROR_ERRNO_EIO;
        }
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot mount additional content '{}': {}", entitlement, error.what());
        return SCE_ERROR_ERRNO_EIO;
    }
    return 0;
}

int unmount_addcont(IOState &io, const std::string &mount_point, const std::string &entitlement) {
    if (mount_point != "addcont0:")
        return SCE_ERROR_ERRNO_EOPNOTSUPP;
    std::lock_guard lock(io.appmeta_mutex);
    const auto entry = io.virtual_pfs_mounts.find({ MountType::AddCont, entitlement });
    if (entry == io.virtual_pfs_mounts.end())
        return SCE_ERROR_ERRNO_ENOENT;
    if (!io.mounts.unmount_directory(entry->second, true)) {
        if (io.mounts.get_directory(entry->second))
            return SCE_ERROR_ERRNO_EBUSY;
        LOG_ERROR("Missing additional content mount for '{}'", entitlement);
        return SCE_ERROR_ERRNO_EIO;
    }
    io.virtual_pfs_mounts.erase(entry);
    return 0;
}

static bool mount_appmeta(IOState &io, const fs::path &vita_fs_path, const std::string &title_id, MountType mount_type, std::string &mount_point) {
    mount_point.clear();
    const bool new_appmeta = mount_type == MountType::AppData && title_id == "new";
    if (title_id.empty() || title_id.size() > 32 || !std::all_of(title_id.begin(), title_id.end(), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        })
        || (string_utils::tolower(title_id) == "new" && !new_appmeta))
        return false;
    const auto ux0 = vita_fs_path / "ux0";
    const auto appmeta = ux0 / "appmeta";
    const auto source = appmeta / title_id;
    std::error_code ec;
    if (!is_plain_component(ux0) || !is_plain_component(appmeta) || !is_plain_component(source) || !fs::is_directory(source, ec) || ec)
        return false;
    const auto canonical_source = fs::canonical(source, ec);
    if (ec)
        return false;
    auto name = allocate_mount_name("ad");
    const auto pfs_name = allocate_mount_name("PD");
    if (name.empty() || pfs_name.empty())
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    bool protected_appmeta = false;
    if (!has_appmeta_pfs(source, protected_appmeta))
        return false;
    std::shared_ptr<SavedataAccess> access;
    if (protected_appmeta && mount_type == MountType::AppData) {
        try {
            access = std::make_shared<SavedataAccess>();
            access->mount_name = pfs_name;
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot prepare writable app metadata mount for '{}': {}", title_id, error.what());
            return false;
        }
    }
    if (!(protected_appmeta
                ? io.mounts.mount_savedata_directory(pfs_name, source)
                : io.mounts.mount_directory(pfs_name, source, {}, {}, title_id, Mode::Mode20)))
        return false;
    const MountKey key{ mount_type, name };
    try {
        if (!io.virtual_pfs_mounts.emplace(key, pfs_name).second) {
            LOG_ERROR("Duplicate app metadata mount alias '{}'", name);
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot release rejected app metadata mount '{}'", pfs_name);
            return false;
        }
        if (access && !io.protected_pfs_accesses.emplace(key, std::move(access)).second) {
            io.virtual_pfs_mounts.erase(key);
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot release rejected app metadata mount '{}'", pfs_name);
            return false;
        }
    } catch (const std::exception &error) {
        io.virtual_pfs_mounts.erase(key);
        io.protected_pfs_accesses.erase(key);
        io.mounts.unmount_directory(pfs_name);
        LOG_ERROR("Cannot publish app metadata mount for '{}': {}", title_id, error.what());
        return false;
    }
    mount_point = std::move(name);
    return true;
}

bool mount_readonly_appmeta(IOState &io, const fs::path &vita_fs_path, const std::string &title_id, std::string &mount_point) {
    return mount_appmeta(io, vita_fs_path, title_id, MountType::AppMeta, mount_point);
}

bool mount_writable_appmeta(IOState &io, const fs::path &vita_fs_path, const std::string &title_id, std::string &mount_point) {
    if (title_id == "new") {
        const auto ux0 = vita_fs_path / "ux0";
        const auto appmeta = ux0 / "appmeta";
        const auto staging = appmeta / title_id;
        if (!is_plain_component(ux0) || !is_plain_component(appmeta)) {
            LOG_ERROR("Cannot prepare writable appmeta under unsafe path '{}'", appmeta);
            return false;
        }
        try {
            if (migrate_appmeta(staging))
                LOG_INFO("Prepared writable appmeta PFS at '{}'", staging);
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot promote staged writable appmeta at '{}': {}", staging, error.what());
            return false;
        }
    }
    return mount_appmeta(io, vita_fs_path, title_id, MountType::AppData, mount_point);
}

bool unmount_appmeta(IOState &io, const std::string &mount_point) {
    if (!is_mount_name(mount_point, "ad"))
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    const auto alias = io.virtual_pfs_mounts.find({ MountType::AppMeta, mount_point });
    if (alias == io.virtual_pfs_mounts.end())
        return false;
    if (!io.mounts.unmount_directory(alias->second)) {
        LOG_ERROR("Missing app metadata mount for '{}'", mount_point);
        return false;
    }
    io.virtual_pfs_mounts.erase(alias);
    return true;
}

static bool mount_readonly_game_data_from_paths(IOState &io, const fs::path &app_root, const fs::path &patch_root,
    const fs::path &license_root, const std::string &title_id, bool require_patch, std::string &mount_point,
    const fs::path &patch_path_override, const fs::path &license_file_override, const fs::path &app_path_override,
    const std::string &content_id, const std::optional<std::array<uint8_t, 16>> &license_key) {
    mount_point.clear();
    if (title_id.empty() || title_id.size() > 32 || !std::all_of(title_id.begin(), title_id.end(), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        }))
        return false;
    const auto app = app_path_override.empty() ? app_root / title_id : app_path_override;
    const auto patch = patch_path_override.empty()
        ? (patch_root.empty() ? fs::path{} : patch_root / title_id)
        : patch_path_override;
    std::error_code ec;
    if (app_path_override.empty()) {
        if (!is_plain_component(app_root.parent_path()) || !is_plain_component(app_root) || !is_plain_component(app))
            return false;
    } else {
        const auto app_root_directory = app_root.parent_path();
        const auto relative_app = app.lexically_relative(app_root_directory);
        const auto relative_parent = relative_app.parent_path();
        const bool direct_ux0_title_directory = fs_utils::path_to_utf8(app_root_directory.filename()) == "ux0"
            && (relative_parent == fs::path("app") || relative_parent == fs::path("patch"));
        if (relative_app.empty() || relative_app.is_absolute()
            || (direct_ux0_title_directory && fs_utils::path_to_utf8(app.filename()) != title_id)
            || !is_plain_component(app_root_directory))
            return false;
        auto current = app_root_directory;
        for (const auto &component : relative_app) {
            if (component.empty() || component == "." || component == "..")
                return false;
            current /= component;
            if (!is_plain_component(current))
                return false;
        }
    }
    if (!fs::is_directory(app, ec) || ec)
        return false;
    const auto canonical_app = fs::canonical(app, ec);
    if (ec)
        return false;
    const bool patch_exists = !patch.empty() && fs::exists(patch, ec);
    if (ec || (require_patch && !patch_exists))
        return false;
    fs::path canonical_patch;
    if (patch_exists) {
        if (patch_path_override.empty()) {
            if (!is_plain_component(patch_root.parent_path()) || !is_plain_component(patch_root)
                || !is_plain_component(patch))
                return false;
        } else {
            const auto ux0 = app_root.parent_path();
            const auto bgdl_root = ux0 / "bgdl";
            const auto task_root = bgdl_root / "t";
            const auto title_root = patch.parent_path();
            const auto task_directory = title_root.parent_path();
            const auto task_id = fs_utils::path_to_utf8(task_directory.filename());
            const auto patch_title_id = fs_utils::path_to_utf8(title_root.filename());
            const auto patch_version = fs_utils::path_to_utf8(patch.filename());
            const bool valid_task_id = task_id.size() == 8 && std::all_of(task_id.begin(), task_id.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
            });
            const bool valid_patch_version = patch_version.size() == 4 && std::all_of(patch_version.begin(), patch_version.end(), [](char c) {
                return c >= '0' && c <= '9';
            });
            if (task_directory.parent_path() != task_root || patch_title_id != title_id
                || !valid_task_id || !valid_patch_version
                || !is_plain_component(ux0) || !is_plain_component(bgdl_root)
                || !is_plain_component(task_root) || !is_plain_component(task_directory)
                || !is_plain_component(title_root) || !is_plain_component(patch))
                return false;
        }
        if (!fs::is_directory(patch, ec) || ec)
            return false;
        canonical_patch = fs::canonical(patch, ec);
        if (ec)
            return false;
    }
    auto name = allocate_mount_name("gp");
    const auto pfs_name = allocate_mount_name("PD");
    if (name.empty() || pfs_name.empty())
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    const auto license_path = license_file_override.empty()
        ? (license_root.empty() ? fs::path{} : license_root / title_id)
        : license_file_override;
    if (!io.mounts.mount_directory(pfs_name, app, patch_exists ? patch : fs::path{}, license_path,
            title_id, Mode::GameData, content_id, false, license_key))
        return false;
    try {
        if (!io.virtual_pfs_mounts.emplace(MountKey{ MountType::GameData, name }, pfs_name).second) {
            LOG_ERROR("Duplicate game data mount alias '{}'", name);
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot release rejected theme mount '{}'", pfs_name);
            return false;
        }
    } catch (const std::exception &error) {
        if (!io.mounts.unmount_directory(pfs_name))
            LOG_ERROR("Cannot release rejected app metadata mount '{}'", pfs_name);
        LOG_ERROR("Cannot publish game data mount for '{}': {}", title_id, error.what());
        return false;
    }
    mount_point = std::move(name);
    return true;
}

bool mount_readonly_game_data(IOState &io, const fs::path &app_path, const std::string &title_id,
    bool require_patch, std::string &mount_point, const fs::path &patch_path, const fs::path &license_file,
    const std::string &content_id, const std::optional<std::array<uint8_t, 16>> &license_key, bool use_default_patch) {
    const auto app_root = app_path.parent_path();
    const auto device_root = app_root.parent_path();
    const auto patch_root = use_default_patch ? device_root / "patch" : fs::path{};
    return mount_readonly_game_data_from_paths(io, app_root, patch_root, device_root / "license" / "app",
        title_id, require_patch, mount_point, patch_path, license_file, app_path, content_id, license_key);
}

bool unmount_game_data(IOState &io, const std::string &mount_point) {
    if (!is_mount_name(mount_point, "gp"))
        return false;
    std::lock_guard lock(io.appmeta_mutex);
    const auto base_mount = io.virtual_pfs_mounts.find(application_game_data_base_key);
    const auto patch_mount = io.virtual_pfs_mounts.find(application_game_data_patch_key);
    if ((base_mount != io.virtual_pfs_mounts.end() && mount_point == base_mount->second)
        || (patch_mount != io.virtual_pfs_mounts.end() && mount_point == patch_mount->second))
        return false;
    const auto alias = io.virtual_pfs_mounts.find({ MountType::GameData, mount_point });
    if (alias == io.virtual_pfs_mounts.end())
        return false;
    if (!io.mounts.unmount_directory(alias->second))
        return false;
    io.virtual_pfs_mounts.erase(alias);
    return true;
}

int mount_app_data(IOState &io, const fs::path &directory, const std::string &title_id,
    const std::string &fixed_mount_point, std::string &mount_point) {
    mount_point.clear();
    std::error_code ec;
    if (!is_plain_component(directory.parent_path().parent_path()) || !is_plain_component(directory.parent_path()) || !is_plain_component(directory)
        || !fs::is_directory(directory, ec) || ec)
        return SCE_ERROR_ERRNO_ENOENT;
    const auto canonical_source = fs::canonical(directory, ec);
    if (ec)
        return SCE_ERROR_ERRNO_ENOENT;

    std::lock_guard lock(io.appmeta_mutex);
    if (!fixed_mount_point.empty()) {
        const MountKey key{ MountType::AppData, fixed_mount_point };
        if (io.virtual_pfs_mounts.contains(key))
            return 0x80800003;
        try {
            io.virtual_pfs_mounts.emplace(key, fixed_mount_point);
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot register app data mount '{}': {}", fixed_mount_point, error.what());
            return SCE_ERROR_ERRNO_ENOMEM;
        }
        mount_point = fixed_mount_point;
        return 0;
    }

    for (const auto &[key, pfs_name] : io.virtual_pfs_mounts) {
        if (key.type != MountType::AppData)
            continue;
        const auto existing = io.mounts.get_directory(pfs_name);
        if (existing && existing->canonical_source == canonical_source)
            return 0x80800003;
    }
    return mount_app_data_alias_locked(io, directory, title_id, mount_point);
}

int mount_app_data_alias_locked(IOState &io, const fs::path &directory, const std::string &title_id,
    std::string &mount_point) {
    const auto alias = allocate_mount_name("ad");
    const auto pfs_name = allocate_mount_name("PD");
    if (alias.empty() || pfs_name.empty())
        return SCE_ERROR_ERRNO_ENOMEM;
    if (!io.mounts.mount_directory(pfs_name, directory, {}, {}, title_id, Mode::Mode20))
        return SCE_ERROR_ERRNO_EIO;
    try {
        if (!io.virtual_pfs_mounts.emplace(MountKey{ MountType::AppData, alias }, pfs_name).second) {
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot release rejected app data mount '{}'", pfs_name);
            return SCE_ERROR_ERRNO_EIO;
        }
    } catch (const std::exception &error) {
        io.virtual_pfs_mounts.erase({ MountType::AppData, alias });
        if (!io.mounts.unmount_directory(pfs_name))
            LOG_ERROR("Cannot release rejected app data mount '{}'", pfs_name);
        LOG_ERROR("Cannot publish app data mount for '{}': {}", directory, error.what());
        return SCE_ERROR_ERRNO_ENOMEM;
    }
    mount_point = alias;
    return 0;
}

bool unmount_app_data(IOState &io, const std::string &mount_point) {
    std::lock_guard lock(io.appmeta_mutex);
    const MountKey key{ MountType::AppData, mount_point };
    const auto alias = io.virtual_pfs_mounts.find(key);
    if (alias == io.virtual_pfs_mounts.end())
        return false;
    if (is_mount_name(mount_point, "ad")) {
        if (!io.mounts.unmount_directory(alias->second))
            return false;
    }
    io.protected_pfs_accesses.erase(key);
    io.virtual_pfs_mounts.erase(alias);
    return true;
}

int mount_trophy_data(IOState &io, const fs::path &directory, const std::string &mount_point,
    const std::string &title_id, const fs::path &patch_root, const fs::path &license_root,
    const fs::path &license_file, const std::string &content_id,
    const std::optional<std::array<uint8_t, 16>> &license_key) {
    if (mount_point != "trophy_src0:" && mount_point != "trophy_sys0:"
        && mount_point != "trophy_dat0:" && mount_point != "trophy_dbk0:")
        return SCE_ERROR_ERRNO_EINVAL;

    const bool source_data = mount_point == "trophy_src0:";
    const bool protected_data = mount_point == "trophy_dat0:" || mount_point == "trophy_dbk0:";
    std::error_code ec;
    const auto leaf = directory.filename().string();
    if (!is_plain_component(directory.parent_path().parent_path()) || !is_plain_component(directory.parent_path())
        || leaf.empty() || leaf == "." || leaf == ".." || leaf.find_first_of("\\/:") != std::string::npos)
        return SCE_ERROR_ERRNO_ENOENT;
    if (source_data && (title_id.empty() || title_id != leaf || patch_root.empty()))
        return SCE_ERROR_ERRNO_EINVAL;

    fs::path patch_directory;
    fs::path license_directory;
    if (source_data) {
        const auto candidate_patch = patch_root / title_id;
        const bool patch_exists = fs::exists(candidate_patch, ec);
        if (ec)
            return SCE_ERROR_ERRNO_EIO;
        if (patch_exists) {
            if (!is_plain_component(patch_root.parent_path()) || !is_plain_component(patch_root)
                || !is_plain_component(candidate_patch) || !fs::is_directory(candidate_patch, ec) || ec)
                return SCE_ERROR_ERRNO_ENOENT;
            patch_directory = candidate_patch;
        }
        license_directory = license_file.empty()
            ? (license_root.empty() ? fs::path{} : license_root / title_id)
            : license_file;
    }

    if (protected_data) {
        try {
            recover_appmeta_migration(directory);
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot recover Trophy data directory '{}': {}", directory, error.what());
            return SCE_ERROR_ERRNO_EIO;
        }
    }
    const bool directory_exists = fs::exists(directory, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
        return SCE_ERROR_ERRNO_EIO;
    if (!directory_exists) {
        if (!protected_data || !fs::is_directory(directory.parent_path(), ec) || ec)
            return SCE_ERROR_ERRNO_ENOENT;
        ec.clear();
    }
    if (directory_exists && (!is_plain_component(directory) || !fs::is_directory(directory, ec) || ec))
        return SCE_ERROR_ERRNO_ENOENT;

    if (protected_data) {
        bool has_pfs = false;
        if (!has_appmeta_pfs(directory, has_pfs))
            return SCE_ERROR_ERRNO_EIO;
        if (!has_pfs) {
            try {
                migrate_appmeta(directory);
            } catch (const std::exception &error) {
                LOG_ERROR("Cannot initialize Trophy data PFS '{}': {}", directory, error.what());
                return SCE_ERROR_ERRNO_EIO;
            }
        }
    }
    if (!is_plain_component(directory) || !fs::is_directory(directory, ec) || ec)
        return SCE_ERROR_ERRNO_ENOENT;

    const MountKey key{ source_data ? MountType::TrophySource : MountType::TrophyData, mount_point };
    const auto pfs_name = allocate_mount_name("PD");
    if (pfs_name.empty())
        return SCE_ERROR_ERRNO_ENOMEM;

    std::lock_guard lock(io.appmeta_mutex);
    if (io.virtual_pfs_mounts.contains(key))
        return 0x80800003;
    std::shared_ptr<SavedataAccess> access;
    if (protected_data) {
        try {
            access = std::make_shared<SavedataAccess>();
            access->mount_name = pfs_name;
            const auto journal = directory / "sce_pfs" / ".vita3k-transaction";
            if (fs::exists(fs::symlink_status(journal)))
                access->store_session(std::make_shared<pfsmgr::PfsSession>(directory));
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot prepare Trophy data PFS '{}': {}", directory, error.what());
            return SCE_ERROR_ERRNO_EIO;
        }
    }
    const bool mounted = protected_data
        ? io.mounts.mount_savedata_directory(pfs_name, directory)
        : source_data
        ? io.mounts.mount_directory(pfs_name, directory, patch_directory, license_directory,
              title_id, Mode::GameData, content_id, false, license_key)
        : io.mounts.mount_directory(pfs_name, directory, {}, {}, {}, Mode::Mode20);
    if (!mounted)
        return SCE_ERROR_ERRNO_EIO;

    try {
        if (!io.virtual_pfs_mounts.emplace(key, pfs_name).second) {
            if (!io.mounts.unmount_directory(pfs_name))
                LOG_ERROR("Cannot roll back trophy mount '{}'", pfs_name);
            return SCE_ERROR_ERRNO_EIO;
        }
        if (protected_data) {
            if (!io.protected_pfs_accesses.emplace(key, std::move(access)).second) {
                io.virtual_pfs_mounts.erase(key);
                if (!io.mounts.unmount_directory(pfs_name))
                    LOG_ERROR("Cannot roll back trophy mount '{}'", pfs_name);
                return SCE_ERROR_ERRNO_EIO;
            }
        }
    } catch (const std::exception &error) {
        io.virtual_pfs_mounts.erase(key);
        io.protected_pfs_accesses.erase(key);
        if (!io.mounts.unmount_directory(pfs_name))
            LOG_ERROR("Cannot roll back trophy mount '{}'", pfs_name);
        LOG_ERROR("Cannot publish trophy mount '{}': {}", mount_point, error.what());
        return SCE_ERROR_ERRNO_ENOMEM;
    }
    return 0;
}

int mount_additional_savedata(IOState &io, const fs::path &directory) {
    const MountKey key{ MountType::SaveData, "savedata1:" };
    std::error_code error;
    if (!is_plain_component(directory.parent_path().parent_path().parent_path())
        || !is_plain_component(directory.parent_path().parent_path())
        || !is_plain_component(directory.parent_path()) || !is_plain_component(directory)
        || !fs::is_directory(directory, error) || error)
        return SCE_ERROR_ERRNO_ENOENT;

    const auto name = allocate_mount_name("gp");
    if (name.empty())
        return SCE_ERROR_ERRNO_ENOMEM;

    std::lock_guard lock(io.appmeta_mutex);
    if (io.virtual_pfs_mounts.contains(key))
        return SCE_ERROR_ERRNO_EBUSY;

    std::shared_ptr<SavedataAccess> access;
    try {
        access = std::make_shared<SavedataAccess>();
        access->mount_name = name;
        const auto journal = directory / "sce_pfs" / ".vita3k-transaction";
        error.clear();
        const auto journal_status = fs::symlink_status(journal, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect savedata transaction journal '{}': {}", journal, error.message());
            return SCE_ERROR_ERRNO_EIO;
        }
        if (!error && fs::exists(journal_status)) {
            if (!fs::is_regular_file(journal_status) || !is_plain_component(journal))
                return SCE_ERROR_ERRNO_EIO;
            access->store_session(std::make_shared<PfsSession>(directory));
        }
    } catch (const std::exception &exception) {
        LOG_ERROR("Cannot prepare additional savedata mount '{}': {}", directory, exception.what());
        return SCE_ERROR_ERRNO_EIO;
    }

    if (!io.mounts.mount_savedata_directory(name, directory))
        return SCE_ERROR_ERRNO_EIO;
    try {
        if (!io.virtual_pfs_mounts.emplace(key, name).second) {
            if (!io.mounts.unmount_directory(name))
                LOG_ERROR("Cannot roll back duplicate additional savedata mount '{}'", name);
            return SCE_ERROR_ERRNO_EBUSY;
        }
        if (!io.protected_pfs_accesses.emplace(key, std::move(access)).second) {
            io.virtual_pfs_mounts.erase(key);
            if (!io.mounts.unmount_directory(name))
                LOG_ERROR("Cannot roll back additional savedata mount '{}'", name);
            return SCE_ERROR_ERRNO_EBUSY;
        }
    } catch (const std::exception &exception) {
        io.virtual_pfs_mounts.erase(key);
        io.protected_pfs_accesses.erase(key);
        if (!io.mounts.unmount_directory(name))
            LOG_ERROR("Cannot roll back additional savedata mount '{}'", name);
        LOG_ERROR("Cannot publish additional savedata mount: {}", exception.what());
        return SCE_ERROR_ERRNO_ENOMEM;
    }
    return 0;
}

int unmount_additional_savedata(IOState &io) {
    std::lock_guard lock(io.appmeta_mutex);
    const MountKey key{ MountType::SaveData, "savedata1:" };
    const auto alias = io.virtual_pfs_mounts.find(key);
    if (alias == io.virtual_pfs_mounts.end())
        return SCE_ERROR_ERRNO_ENOENT;
    if (!io.mounts.unmount_directory(alias->second, true)) {
        if (io.mounts.get_directory(alias->second))
            return SCE_ERROR_ERRNO_EBUSY;
        LOG_ERROR("Missing additional savedata mount '{}'", alias->second);
        return SCE_ERROR_ERRNO_EIO;
    }
    io.protected_pfs_accesses.erase(key);
    io.virtual_pfs_mounts.erase(alias);
    return 0;
}

bool unmount_trophy_data(IOState &io, const std::string &mount_point) {
    std::lock_guard lock(io.appmeta_mutex);
    const MountKey key{ mount_point == "trophy_src0:" ? MountType::TrophySource : MountType::TrophyData, mount_point };
    const auto alias = io.virtual_pfs_mounts.find(key);
    if (alias == io.virtual_pfs_mounts.end())
        return false;
    if (!io.mounts.unmount_directory(alias->second)) {
        LOG_ERROR("Missing trophy pseudo-drive for '{}'", mount_point);
        return false;
    }
    io.protected_pfs_accesses.erase(key);
    io.virtual_pfs_mounts.erase(alias);
    if (mount_point == "trophy_dat0:")
        io.device_paths.trophy_data_title_id.clear();
    if (mount_point == "trophy_src0:") {
        io.device_paths.trophy_source_process_id.reset();
        io.device_paths.trophy_source_title_id.clear();
        io.device_paths.trophy_source_title_name.clear();
    }
    if (io.device_paths.trophy_relative_mount == mount_point)
        io.device_paths.trophy_relative_mount.clear();
    return true;
}

static bool prepare_copy_destination(const fs::path &destination, bool directory) {
    const auto status = fs::symlink_status(destination);
    if (!fs::exists(status))
        return true;
    if (!fs::is_regular_file(status) && !fs::is_directory(status)) {
        LOG_ERROR("Unsupported copy destination '{}'", destination);
        return false;
    }
    if (fs::is_directory(status) != directory)
        fs::remove_all(destination);
    return true;
}

static bool copy_metadata(const fs::path &source, const fs::path &destination, bool regenerate_ebootparam = false) {
    const auto status = fs::symlink_status(source);
    if (!fs::exists(status)) {
        LOG_ERROR("Required appmeta source is missing: '{}'", source);
        return false;
    }
    if (fs::is_symlink(status)) {
        LOG_ERROR("Symlinks are not supported in appmeta sources: '{}'", source);
        return false;
    }
    if (fs::is_regular_file(status)) {
        if (!prepare_copy_destination(destination, false))
            return false;
        fs::create_directories(destination.parent_path());
        fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
        return true;
    }
    if (!fs::is_directory(status)) {
        LOG_ERROR("Unsupported appmeta source '{}'", source);
        return false;
    }
    if (!prepare_copy_destination(destination, true))
        return false;
    fs::create_directories(destination);
    for (const auto &entry : fs::directory_iterator(source)) {
        if (regenerate_ebootparam && string_utils::tolower(fs_utils::path_to_utf8(entry.path().filename())) == "ebootparam.bin") {
            if (!fs::is_regular_file(entry.symlink_status())) {
                LOG_ERROR("Invalid existing ebootparam '{}'", entry.path());
                return false;
            }
            continue;
        }
        if (!copy_metadata(entry.path(), destination / entry.path().filename()))
            return false;
    }
    return true;
}

enum class CopySelection { AppmetaRoot,
    AppmetaRetail,
    All,
    ThemeRoot };

static bool copy_mounted_data(IOState &io, const fs::path &vita_fs_path, const std::string &source,
    const fs::path &destination, CopySelection selection, const fs::path &patch_root, size_t depth = 0) {
    const char *context = selection == CopySelection::ThemeRoot ? "theme" : "appmeta";
    if (depth > 128) {
        LOG_ERROR("{} directory nesting is too deep: '{}'", context, source);
        return false;
    }
    const auto fd = open_dir(io, source.c_str(), vita_fs_path, context);
    if (fd < 0) {
        LOG_ERROR("Cannot open mounted {} directory '{}'", context, source);
        return false;
    }
    struct DirectoryGuard {
        IOState &io;
        SceUID fd;
        const char *context;
        ~DirectoryGuard() {
            if (fd >= 0 && close_dir(io, fd, context) < 0)
                LOG_WARN("Cannot close {} directory descriptor {}", context, fd);
        }
    } directory{ io, fd, context };
    bool prepared = false;
    const auto prepare_directory = [&] {
        if (!prepared) {
            if (!prepare_copy_destination(destination, true))
                return false;
            fs::create_directories(destination);
            prepared = true;
        }
        return true;
    };
    if (selection != CopySelection::AppmetaRetail && !prepare_directory())
        return false;
    bool found_required_file = false;
    SceIoDirent entry{};
    int result = 0;
    while ((result = read_dir(io, fd, &entry, vita_fs_path, context)) > 0) {
        const std::string name(entry.d_name);
        if (selection == CopySelection::AppmetaRoot && name != "param.sfo" && name != "param2.sfo"
            && name != "icon0.png" && name != "pic0.png" && name != "livearea" && name != "retail")
            continue;
        if (selection == CopySelection::AppmetaRetail && name != "livearea")
            continue;
        const auto component = fs_utils::utf8_to_path(name);
        if (name.empty() || name == "." || name == ".." || name.find_first_of("\\/:") != std::string::npos
            || component.has_root_path() || component.filename() != component) {
            LOG_ERROR("Invalid mounted {} entry '{}'", context, name);
            return false;
        }
        const auto child_source = source + "/" + name;
        const auto child_destination = destination / component;
        if (!patch_root.empty()) {
            // Existing appmeta already contains prior updates; only apply files supplied by this patch.
            const auto resolved = expand_path(io, child_source.c_str(), vita_fs_path);
            if (resolved.empty()) {
                LOG_ERROR("Cannot resolve mounted {} entry '{}'", context, child_source);
                return false;
            }
            const auto relative = resolved.lexically_relative(patch_root);
            if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
                continue;
        }
        if (!prepare_directory())
            return false;
        const auto file_type = entry.d_stat.st_mode & SCE_S_IFMT;
        if (selection == CopySelection::ThemeRoot && file_type == SCE_S_IFDIR)
            continue;
        if (selection == CopySelection::ThemeRoot && name == "theme.xml" && file_type == SCE_S_IFREG)
            found_required_file = true;
        if (selection == CopySelection::AppmetaRoot && name == "param.sfo") {
            if (file_type != SCE_S_IFREG) {
                LOG_ERROR("Invalid mounted appmeta param.sfo");
                return false;
            }
            found_required_file = true;
        }
        if (selection == CopySelection::AppmetaRoot && name == "retail" && file_type != SCE_S_IFDIR) {
            LOG_ERROR("Invalid retail metadata directory");
            return false;
        }
        if (file_type == SCE_S_IFDIR) {
            if (!copy_mounted_data(io, vita_fs_path, child_source, child_destination,
                    selection == CopySelection::AppmetaRoot && name == "retail" ? CopySelection::AppmetaRetail : CopySelection::All, patch_root, depth + 1))
                return false;
        } else if (file_type == SCE_S_IFREG) {
            std::vector<uint8_t> data;
            if (!read_file_to_buffer(io, child_source.c_str(), vita_fs_path, data, context)) {
                LOG_ERROR("Cannot read mounted {} file '{}'", context, child_source);
                return false;
            }
            if (!prepare_copy_destination(child_destination, false))
                return false;
            std::ofstream output(child_destination, std::ios::binary | std::ios::trunc);
            if (!output || !output.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()))) {
                LOG_ERROR("Cannot write {} file '{}'", context, child_destination);
                return false;
            }
            output.close();
            if (!output) {
                LOG_ERROR("Cannot finish writing {} file '{}'", context, child_destination);
                return false;
            }
        } else {
            LOG_ERROR("Unsupported mounted {} entry '{}'", context, child_source);
            return false;
        }
    }
    if (result < 0) {
        LOG_ERROR("Cannot read mounted {} directory '{}'", context, source);
        return false;
    }
    if (selection == CopySelection::AppmetaRoot && !found_required_file) {
        LOG_ERROR("Mounted game is missing sce_sys/param.sfo");
        return false;
    }
    if (selection == CopySelection::ThemeRoot && !found_required_file) {
        LOG_ERROR("Mounted theme is missing theme.xml");
        return false;
    }
    if (close_dir(io, fd, context) < 0) {
        LOG_ERROR("Cannot close mounted {} directory '{}'", context, source);
        return false;
    }
    directory.fd = -1;
    return true;
}

bool copy_theme_data(IOState &io, const fs::path &vita_fs_path, const fs::path &directory, const fs::path &destination) {
    std::string mount_point;
    bool is_protected = false;
    if (!mount_theme_data(io, directory, mount_point, is_protected))
        return false;
    struct MountGuard {
        IOState &io;
        const std::string &point;
        bool mounted = true;
        ~MountGuard() {
            if (mounted && !unmount_theme_data(io, point))
                LOG_ERROR("Cannot unmount theme data '{}'", point);
        }
    } mount{ io, mount_point };
    try {
        if (!copy_mounted_data(io, vita_fs_path, mount_point, destination, CopySelection::ThemeRoot, {}))
            return false;
        if (!unmount_theme_data(io, mount_point)) {
            LOG_ERROR("Cannot unmount theme data: {}", mount_point);
            return false;
        }
        mount.mounted = false;
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot copy theme '{}': {}", directory, error.what());
        return false;
    }
}

static bool read_appmeta_self_header(IOState &io, const fs::path &vita_fs_path, const std::string &mount_point, std::vector<uint8_t> &result) {
    constexpr size_t fixed_header_size = 120;
    constexpr uint64_t max_header_size = 16 * 1024 * 1024;
    const auto path = mount_point + "/eboot.bin";
    const auto fd = open_file(io, path.c_str(), SCE_O_RDONLY, 0, vita_fs_path, "appmeta");
    if (fd < 0) {
        LOG_ERROR("Cannot open mounted eboot.bin");
        return false;
    }
    struct FileGuard {
        IOState &io;
        SceUID fd;
        ~FileGuard() {
            if (fd >= 0 && close_file(io, fd, "appmeta") < 0)
                LOG_WARN("Cannot close mounted eboot.bin");
        }
    } file{ io, fd };
    const auto file_size = seek_file(fd, 0, SCE_SEEK_END, io, "appmeta");
    if (file_size < static_cast<SceOff>(fixed_header_size) || seek_file(fd, 0, SCE_SEEK_SET, io, "appmeta") < 0) {
        LOG_ERROR("Cannot determine mounted eboot.bin size");
        return false;
    }
    const auto read_exact = [&](uint8_t *data, size_t size) {
        size_t offset = 0;
        while (offset < size) {
            const auto count = static_cast<SceSize>(std::min<size_t>(size - offset, 1024 * 1024));
            const auto read = read_file(data + offset, io, fd, count, "appmeta");
            if (read <= 0) {
                LOG_ERROR("Cannot read complete mounted eboot.bin header");
                return false;
            }
            offset += static_cast<size_t>(read);
        }
        return true;
    };
    std::array<uint8_t, fixed_header_size> fixed{};
    if (!read_exact(fixed.data(), fixed.size()))
        return false;
    uint64_t header_size = 0;
    for (size_t i = 0; i < 8; ++i)
        header_size |= uint64_t(fixed[16 + i]) << (8 * i);
    if (header_size < fixed.size() || header_size > max_header_size || header_size > static_cast<uint64_t>(file_size)) {
        LOG_ERROR("Invalid mounted eboot.bin header size");
        return false;
    }
    std::vector<uint8_t> header(static_cast<size_t>(header_size));
    std::copy(fixed.begin(), fixed.end(), header.begin());
    if (!read_exact(header.data() + fixed.size(), header.size() - fixed.size()))
        return false;
    if (close_file(io, fd, "appmeta") < 0) {
        LOG_ERROR("Cannot close mounted eboot.bin");
        return false;
    }
    file.fd = -1;
    result = std::move(header);
    return true;
}

bool copy_appmeta(IOState &io, const fs::path &vita_fs_path, const std::string &title_id,
    const fs::path &destination, const fs::path &existing_appmeta, bool require_patch, std::vector<uint8_t> *self_header) {
    if (self_header)
        self_header->clear();
    std::string mount_point;
    if (!mount_readonly_game_data(io, vita_fs_path / "ux0" / "app" / title_id, title_id, require_patch, mount_point)) {
        LOG_ERROR("Cannot mount game data for appmeta: {}", title_id);
        return false;
    }
    struct MountGuard {
        IOState &io;
        const std::string &point;
        bool mounted = true;
        ~MountGuard() {
            if (mounted && !unmount_game_data(io, point))
                LOG_WARN("Cannot unmount appmeta game data '{}'", point);
        }
    } mount{ io, mount_point };
    try {
        if (!existing_appmeta.empty()) {
            bool protected_appmeta = false;
            if (!has_appmeta_pfs(existing_appmeta, protected_appmeta))
                return false;
            if (protected_appmeta) {
                if (fs::absolute(existing_appmeta).lexically_normal() != fs::absolute(vita_fs_path / "ux0" / "appmeta" / title_id).lexically_normal()) {
                    LOG_ERROR("Invalid protected appmeta source '{}'", existing_appmeta);
                    return false;
                }
                std::string old_mount;
                if (!mount_readonly_appmeta(io, vita_fs_path, title_id, old_mount)) {
                    LOG_ERROR("Cannot mount previous protected appmeta for '{}'", title_id);
                    return false;
                }
                struct PreviousMountGuard {
                    IOState &io;
                    const std::string &point;
                    bool mounted = true;
                    ~PreviousMountGuard() {
                        if (mounted && !unmount_appmeta(io, point))
                            LOG_ERROR("Cannot unmount previous appmeta '{}'", point);
                    }
                } previous{ io, old_mount };
                if (!copy_mounted_data(io, vita_fs_path, old_mount, destination, CopySelection::AppmetaRoot, {}))
                    return false;
                if (!unmount_appmeta(io, old_mount)) {
                    LOG_ERROR("Cannot unmount previous protected appmeta '{}'", old_mount);
                    return false;
                }
                previous.mounted = false;
            } else {
                if (!copy_metadata(existing_appmeta, destination, self_header != nullptr))
                    return false;
            }
        }
        const auto patch = vita_fs_path / "ux0" / "patch" / title_id;
        if (!copy_mounted_data(io, vita_fs_path, mount_point + "/sce_sys", destination, CopySelection::AppmetaRoot,
                existing_appmeta.empty() ? fs::path{} : fs::absolute(patch)))
            return false;
        std::vector<uint8_t> header;
        if (self_header && !read_appmeta_self_header(io, vita_fs_path, mount_point, header))
            return false;
        if (!unmount_game_data(io, mount_point)) {
            LOG_ERROR("Cannot unmount appmeta game data: {}", mount_point);
            return false;
        }
        mount.mounted = false;
        if (self_header)
            *self_header = std::move(header);
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot copy appmeta for '{}': {}", title_id, error.what());
        return false;
    }
}

bool read_update_history(IOState &io, const fs::path &vita_fs_path, const std::string &app_path,
    const std::string &title_id, int language, std::vector<uint8_t> &xml) {
    xml.clear();
    if (app_path != "ux0:app/" + title_id && app_path != "ux0:/app/" + title_id) {
        LOG_WARN("Unsupported application path for update history: '{}'", app_path);
        return false;
    }
    std::string mount_point;
    if (!mount_readonly_game_data(io, vita_fs_path / "ux0" / "app" / title_id, title_id, false, mount_point)) {
        LOG_WARN("Cannot mount game data for update history of '{}'", title_id);
        return false;
    }
    struct MountGuard {
        IOState &io;
        const std::string &point;
        ~MountGuard() {
            if (!unmount_game_data(io, point))
                LOG_WARN("Failed to unmount update history source '{}'", point);
        }
    } mount{ io, mount_point };

    const auto directory = mount_point + "/sce_sys/changeinfo/";
    const auto localized = directory + fmt::format("changeinfo_{:02}.xml", language);
    int open_error = 0;
    bool read = read_file_to_buffer(io, localized.c_str(), vita_fs_path, xml, "update_history", 16 * 1024 * 1024, &open_error, true);
    if (!read && open_error == SCE_ERROR_ERRNO_ENOENT) {
        const auto fallback = directory + "changeinfo.xml";
        read = read_file_to_buffer(io, fallback.c_str(), vita_fs_path, xml, "update_history", 16 * 1024 * 1024, &open_error, true);
    }
    if (!read || xml.empty()) {
        LOG_WARN("Failed to read update history for '{}' (open error {})", title_id, open_error);
        return false;
    }
    return true;
}

bool read_manual_pages(IOState &io, const fs::path &vita_fs_path, const std::string &app_path,
    const std::string &title_id, int language, const char *export_name, const std::function<bool(const std::vector<uint8_t> &, unsigned int)> &consume_page) {
    const bool mount_game = app_path == "ux0:app/" + title_id || app_path == "ux0:/app/" + title_id;
    std::string mount_point;
    if (mount_game && !mount_readonly_game_data(io, vita_fs_path / "ux0" / "app" / title_id, title_id, false, mount_point)) {
        LOG_ERROR("Cannot mount manual for '{}'", title_id);
        return false;
    }
    struct MountGuard {
        IOState &io;
        const std::string &point;
        ~MountGuard() {
            if (!point.empty() && !unmount_game_data(io, point))
                LOG_WARN("Cannot unmount manual source '{}'", point);
        }
    } mount{ io, mount_point };

    const auto read_page = [&](const fs::path &relative, std::vector<uint8_t> &data, const char *export_name) -> int {
        // Read manual image from file buffer and check if it exists
        if (mount_game) {
            int open_error = 0;
            const auto path = mount_point + "/" + relative.generic_string();
            if (read_file_to_buffer(io, path.c_str(), vita_fs_path, data, export_name, std::numeric_limits<int>::max(), &open_error, true))
                return 0;
            if (open_error == SCE_ERROR_ERRNO_ENOENT) {
                try {
                    const auto host = expand_path(io, path.c_str(), vita_fs_path);
                    if (host.empty())
                        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
                    std::error_code error;
                    const auto status = fs::symlink_status(host, error);
                    if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status)))
                        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
                } catch (const fs::filesystem_error &error) {
                    LOG_ERROR("Cannot inspect manual page '{}': {}", path, error.what());
                }
            }
            LOG_ERROR("Cannot open or read mounted manual page '{}'", path);
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        const auto path = vfs::resolve_app_path(vita_fs_path, app_path, relative, title_id);
        std::error_code error;
        const auto status = fs::status(path, error);
        if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status)))
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (error || !fs::is_regular_file(status) || !fs_utils::read_data(path, data) || data.size() > std::numeric_limits<int>::max()) {
            LOG_ERROR("Cannot read manual page '{}'", path);
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        return 0;
    };

    fs::path base = "sce_sys/manual";
    auto localized = base / fmt::format("{:02}", language);
    std::vector<uint8_t> data;
    auto result = read_page(localized / "001.png", data, export_name);
    if (result == 0)
        base = std::move(localized);
    else if (result == SCE_ERROR_ERRNO_ENOENT)
        result = read_page(base / "001.png", data, export_name);
    if (result != 0) {
        LOG_ERROR("Cannot read first manual page for '{}' (error {})", title_id, result);
        return false;
    }
    if (!consume_page(data, 1))
        return false;
    for (unsigned int page = 2; page <= 999; ++page) {
        // Get manual page path
        result = read_page(base / fmt::format("{:03}.png", page), data, export_name);
        if (result == SCE_ERROR_ERRNO_ENOENT)
            return true;
        if (result != 0) {
            LOG_ERROR("Cannot read manual page {} for '{}' (error {})", page, title_id, result);
            return false;
        }
        if (!consume_page(data, page))
            return false;
    }
    return true;
}

bool mount_application_game_data(IOState &io, const fs::path &app_path, const fs::path &license_file,
    const std::string &content_id, const std::optional<std::array<uint8_t, 16>> &license_key) {
    if ((io.app_path != "ux0:app/" + io.title_id && io.app_path != "pd0:app/" + io.title_id) || io.title_id.empty())
        return true;
    const auto param_sfo = app_path / "sce_sys" / "param.sfo";
    std::error_code sfo_error;
    const auto sfo_status = fs::symlink_status(param_sfo, sfo_error);
    if (sfo_error == std::errc::no_such_file_or_directory || (!sfo_error && !fs::is_regular_file(sfo_status))) {
        LOG_INFO("Skipping application game-data mount for '{}' because it has no regular param.sfo", io.title_id);
        return true;
    }
    if (sfo_error) {
        LOG_ERROR("Cannot inspect application param.sfo '{}': {}", param_sfo, sfo_error.message());
        return false;
    }
    if (io.title_id.size() > 32 || !std::all_of(io.title_id.begin(), io.title_id.end(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        })) {
        LOG_ERROR("Cannot mount application with invalid title ID '{}'.", io.title_id);
        return false;
    }
    if (io.virtual_pfs_mounts.contains(application_game_data_base_key)) {
        LOG_ERROR("Application game data is already mounted for '{}'", io.title_id);
        return false;
    }
    std::string mount;
    if (!mount_readonly_game_data(io, app_path, io.title_id, false, mount, {}, license_file, content_id, license_key)) {
        LOG_ERROR("Cannot mount application game data for '{}'", io.title_id);
        return false;
    }
    auto patch_mount = allocate_mount_name("gp");
    const auto patch_pfs_mount = allocate_mount_name("PD");
    if (patch_mount.empty() || patch_pfs_mount.empty()) {
        LOG_ERROR("Cannot allocate patch mount for '{}'", io.title_id);
        if (!unmount_game_data(io, mount))
            LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
        return false;
    }
    std::unique_lock lock(io.appmeta_mutex);
    const auto base_alias = io.virtual_pfs_mounts.find({ MountType::GameData, mount });
    const auto base = base_alias == io.virtual_pfs_mounts.end() ? std::nullopt : io.mounts.get_directory(base_alias->second);
    if (!base) {
        LOG_ERROR("Missing application game mount '{}'", mount);
        lock.unlock();
        if (!unmount_game_data(io, mount))
            LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
        return false;
    }
    bool has_patch = false;
    if (!base->patch.empty()) {
        const auto base_name = base_alias->second;
        try {
            const auto [alias, inserted] = io.virtual_pfs_mounts.emplace(MountKey{ MountType::GameData, patch_mount }, patch_pfs_mount);
            if (!inserted) {
                LOG_ERROR("Duplicate application patch alias '{}'", patch_mount);
                lock.unlock();
                if (!unmount_game_data(io, mount))
                    LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
                return false;
            }
            has_patch = true;
            bool split = false;
            try {
                split = io.mounts.split_patch(base_name, patch_pfs_mount);
            } catch (const std::exception &error) {
                LOG_ERROR("Cannot separate application patch for '{}': {}", io.title_id, error.what());
            }
            if (!split) {
                LOG_ERROR("Cannot separate application patch for '{}'", io.title_id);
                io.virtual_pfs_mounts.erase(alias);
                lock.unlock();
                if (!unmount_game_data(io, mount))
                    LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
                return false;
            }
        } catch (const std::exception &error) {
            LOG_ERROR("Cannot mount application patch for '{}': {}", io.title_id, error.what());
            lock.unlock();
            if (!unmount_game_data(io, mount))
                LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
            return false;
        }
    }
    try {
        if (!io.virtual_pfs_mounts.emplace(application_game_data_base_key, mount).second) {
            LOG_ERROR("Application game data is already registered for '{}'", io.title_id);
            lock.unlock();
            if (!unmount_game_data(io, mount))
                LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
            return false;
        }
        if (has_patch && !io.virtual_pfs_mounts.emplace(application_game_data_patch_key, patch_mount).second) {
            io.virtual_pfs_mounts.erase(application_game_data_base_key);
            LOG_ERROR("Application patch is already registered for '{}'", io.title_id);
            lock.unlock();
            if (!unmount_game_data(io, patch_mount))
                LOG_ERROR("Cannot release rejected application patch mount '{}'", patch_mount);
            if (!unmount_game_data(io, mount))
                LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
            return false;
        }
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot register application game mounts for '{}': {}", io.title_id, error.what());
        io.virtual_pfs_mounts.erase(application_game_data_base_key);
        io.virtual_pfs_mounts.erase(application_game_data_patch_key);
        lock.unlock();
        if (has_patch && !unmount_game_data(io, patch_mount))
            LOG_ERROR("Cannot release rejected application patch mount '{}'", patch_mount);
        if (!unmount_game_data(io, mount))
            LOG_ERROR("Cannot release rejected application game data mount '{}'", mount);
        return false;
    }
    LOG_INFO("Mounted application game layers for '{}'", io.title_id);
    return true;
}

bool Mounts::mount_directory(const std::string &name, const std::filesystem::path &base,
    const std::filesystem::path &patch, const std::filesystem::path &license_directory,
    const std::string &title_id, pfsmgr::Mode mode, const std::string &content_id, bool track_open_handles,
    const std::optional<std::array<uint8_t, 16>> &license_key, const bool patch_is_host_directory) {
    if (name.empty()) {
        LOG_ERROR("VFS: empty mount name");
        return false;
    }
    if (mode != pfsmgr::Mode::Mode20 && !pfsmgr::validate_read_mode(mode))
        return false;

    pfsmgr::MountedLayers layers;
    try {
        std::error_code error;
        const auto source = std::filesystem::absolute(base, error);
        if (error) {
            LOG_ERROR("Cannot resolve mount path '{}': {}", base, error.message());
            return false;
        }
        const auto canonical_source = std::filesystem::canonical(source, error);
        if (error) {
            LOG_ERROR("Cannot canonicalize mount path '{}': {}", source, error.message());
            return false;
        }
        const auto patch_path = patch.empty() ? std::filesystem::path{} : std::filesystem::absolute(patch, error);
        if (error) {
            LOG_ERROR("Cannot resolve mount patch '{}': {}", patch, error.message());
            return false;
        }
        const auto canonical_patch = patch.empty() ? std::filesystem::path{} : std::filesystem::canonical(patch_path, error);
        if (error) {
            LOG_ERROR("Cannot canonicalize mount patch '{}': {}", patch_path, error.message());
            return false;
        }
        auto pfs_patch_path = patch_is_host_directory ? std::filesystem::path{} : patch_path;
        if (mode != pfsmgr::Mode::Mode20 && !patch_is_host_directory && !patch_path.empty()) {
            bool patch_has_databases = false;
            if (!pfsmgr::has_databases(patch_path, patch_has_databases))
                return false;
            if (!patch_has_databases)
                pfs_patch_path.clear();
        }
        if (mode != pfsmgr::Mode::Mode20) {
            const auto mounted = volumes_.mount(source, pfs_patch_path, license_directory, title_id, mode, content_id, license_key);
            if (!mounted)
                return false;
            layers = *mounted;
        }

        std::lock_guard lock(mutex_);
        const auto base_mode = mode == pfsmgr::Mode::GameData && layers.base == pfsmgr::no_mount ? pfsmgr::Mode::Mode20 : mode;
        const auto patch_mode = mode == pfsmgr::Mode::GameData && layers.patch == pfsmgr::no_mount ? pfsmgr::Mode::Mode20 : mode;
        MountedDirectory directory{ source, canonical_source, patch_path, canonical_patch, layers, base_mode, patch_mode,
            track_open_handles ? std::make_shared<int>(0) : std::shared_ptr<void>{} };
        if (!directories_.emplace(name, std::move(directory)).second) {
            volumes_.unmount(layers);
            LOG_ERROR("VFS: mount name already exists: {}", name);
            return false;
        }
        return true;
    } catch (const std::exception &error) {
        volumes_.unmount(layers);
        LOG_ERROR("Cannot mount directory '{}': {}", name, error.what());
        return false;
    }
}

bool Mounts::mount_savedata_directory(const std::string &name, const std::filesystem::path &base,
    const std::optional<std::array<uint8_t, 16>> &key) {
    if (name.empty()) {
        LOG_ERROR("VFS: empty mount name");
        return false;
    }
    try {
        std::error_code error;
        const auto source = std::filesystem::absolute(base, error);
        if (error) {
            LOG_ERROR("Cannot resolve savedata path '{}': {}", base, error.message());
            return false;
        }
        const auto canonical_source = std::filesystem::canonical(source, error);
        if (error) {
            LOG_ERROR("Cannot canonicalize savedata path '{}': {}", source, error.message());
            return false;
        }
        const auto id = volumes_.mount_savedata_volume(source, key);
        if (!id)
            return false;
        const pfsmgr::MountedLayers layers{ *id, pfsmgr::no_mount };
        std::lock_guard lock(mutex_);
        MountedDirectory directory{ source, canonical_source, {}, {}, layers, pfsmgr::Mode::Mode5,
            pfsmgr::Mode::Mode5, std::make_shared<int>(0) };
        if (!directories_.emplace(name, std::move(directory)).second) {
            volumes_.unmount(layers);
            LOG_ERROR("VFS: mount name already exists: {}", name);
            return false;
        }
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot mount savedata '{}': {}", base, error.what());
        return false;
    }
}

bool Mounts::refresh_savedata_directory(const std::string &name) {
    pfsmgr::MountId id = pfsmgr::no_mount;
    {
        std::lock_guard lock(mutex_);
        const auto directory = directories_.find(name);
        if (directory == directories_.end() || directory->second.mode != pfsmgr::Mode::Mode5) {
            LOG_ERROR("VFS: missing savedata mount '{}'", name);
            return false;
        }
        id = directory->second.layers.base;
    }
    return volumes_.refresh_savedata_volume(id);
}

std::optional<MountedDirectory> Mounts::get_directory(const std::string &name) const {
    std::lock_guard lock(mutex_);
    const auto it = directories_.find(name);
    if (it == directories_.end())
        return std::nullopt;
    return it->second;
}

bool Mounts::unmount_directory(const std::string &name, bool require_idle) {
    pfsmgr::MountedLayers layers;
    {
        std::lock_guard lock(mutex_);
        const auto it = directories_.find(name);
        if (it == directories_.end() || (require_idle && it->second.lease && it->second.lease.use_count() > 1))
            return false;
        layers = it->second.layers;
        directories_.erase(it);
    }
    volumes_.unmount(layers);
    return true;
}

bool Mounts::split_patch(const std::string &base_name, const std::string &patch_name) {
    std::lock_guard lock(mutex_);
    const auto base = directories_.find(base_name);
    if (base == directories_.end() || base->second.patch.empty() || directories_.contains(patch_name))
        return false;
    const auto &entry = base->second;
    MountedDirectory patch{ entry.patch, entry.canonical_patch, {}, {}, { entry.layers.patch, pfsmgr::no_mount }, entry.patch_mode,
        entry.patch_mode, entry.lease };
    directories_.emplace(patch_name, std::move(patch));
    auto &updated_base = directories_.at(base_name);
    updated_base.patch.clear();
    updated_base.canonical_patch.clear();
    updated_base.layers.patch = pfsmgr::no_mount;
    return true;
}

std::shared_ptr<const pfsmgr::Layer> Mounts::get(pfsmgr::MountId id) const {
    return volumes_.get(id);
}

void Mounts::unmount(pfsmgr::MountedLayers layers) {
    volumes_.unmount(layers);
}

void Mounts::clear(std::int32_t process_id) {
    struct MountToRelease {
        std::string name;
        std::filesystem::path source;
        std::filesystem::path patch;
        pfsmgr::MountedLayers layers;
    };
    std::vector<MountToRelease> mounts;
    {
        std::lock_guard lock(mutex_);
        for (auto it = directories_.begin(); it != directories_.end();) {
            mounts.push_back({ it->first, it->second.source, it->second.patch, it->second.layers });
            it = directories_.erase(it);
        }
    }
    for (const auto &mount : mounts) {
        LOG_INFO("Process {} deinit unmounting VFS mount '{}' (source '{}', patch '{}')",
            process_id, mount.name, mount.source, mount.patch);
        volumes_.unmount(mount.layers);
        LOG_INFO("Process {} deinit unmounted VFS mount '{}'", process_id, mount.name);
    }
}

size_t Mounts::size() const {
    return volumes_.size();
}

} // namespace vfs

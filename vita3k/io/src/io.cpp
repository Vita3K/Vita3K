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

#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <io/types.h>
#include <io/util.h>
#include <io/vfs.h>

#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <mem/ptr.h>
#include <pfsmgr/functions.h>
#include <rtc/rtc.h>
#include <util/log.h>
#include <util/preprocessor.h>
#include <util/string_utils.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

#if defined(__aarch64__) && defined(__APPLE__)
#define stat64 stat
#endif

// ****************************
// * Utility functions *
// ****************************

static int io_error_impl(const int retval, const char *export_name, const char *func_name) {
    LOG_WARN("{} ({}) returned {}", func_name, export_name, log_hex(retval));
    return retval;
}

static bool overlaps_savedata_mount(IOState &io, const fs::path &path) {
    return vfs::overlaps_savedata_path(io, path);
}

#define IO_ERROR(retval) io_error_impl(retval, export_name, __func__)
#define IO_ERROR_UNK() IO_ERROR(-1)

using fs_utils::is_plain_component;

constexpr bool log_file_op = true;
constexpr bool log_file_read = false;
constexpr bool log_file_seek = false;
constexpr bool log_file_stat = false;

AsyncIoRequest::~AsyncIoRequest() {
    if (worker.joinable())
        worker.join();
    if (cleanup)
        cleanup();
}

static fs::path expand_unresolved_path(IOState &io, const char *path, const fs::path &vita_fs_path);
static fs::path find_host_path(IOState &io, const fs::path &path);
static fs::path appmeta_host_path(IOState &io, const char *path, bool allow_missing_savedata_leaf = false, bool allow_missing_trophy_leaf = false);

static bool is_trophy_mount_name(std::string_view name) {
    return vfs::is_trophy_mount(name);
}

static bool is_appmeta_path(std::string_view path) {
    return vfs::is_mount_path(path);
}

static bool is_app_data_mount(IOState &io, std::string_view path) {
    return vfs::is_app_data_mount(io, path);
}

static std::string resolve_mount_alias(const IOState &io, const std::string &key) {
    return vfs::resolve_mount_alias(io, key);
}

static std::string mounted_path_key(const IOState &io, const std::string &path) {
    return vfs::mounted_path_key(io, path);
}

static std::vector<fs::path> appmeta_host_paths(IOState &io, const char *path, bool allow_missing_savedata_leaf = false, bool allow_missing_trophy_leaf = false) {
    return vfs::resolve_mount_paths(io, path, allow_missing_savedata_leaf, allow_missing_trophy_leaf,
        [&io](const fs::path &candidate) { return find_host_path(io, candidate); });
}

static fs::path appmeta_host_path(IOState &io, const char *path, bool allow_missing_savedata_leaf, bool allow_missing_trophy_leaf) {
    return vfs::resolve_mount_path(io, path, allow_missing_savedata_leaf, allow_missing_trophy_leaf,
        [&io](const fs::path &candidate) { return find_host_path(io, candidate); });
}

static bool game_data_path_is_tracked(IOState &io, const std::string &path) {
    return vfs::path_is_tracked(io, path);
}

static std::optional<vfs::ResolvedMountLayer> game_data_layer(IOState &io, const char *path, const fs::path &host) {
    return vfs::resolve_mount_layer(io, path, host);
}

namespace vfs {

bool read_file(const VitaIoDevice device, FileBuffer &buf, const fs::path &vita_fs_path, const fs::path &vfs_file_path) {
    const auto host_file_path = device::construct_emulated_path(device, vfs_file_path, vita_fs_path);
    return fs_utils::read_data(host_file_path, buf);
}

fs::path get_app_base_path(const fs::path &vita_fs_path, const std::string &app_path) {
    IOState io{};
    io.app_path = app_path;
    init_device_paths(io, vita_fs_path);
    if (io.device_paths.app0_device == VitaIoDevice::_INVALID || io.device_paths.app0.empty()) {
        LOG_ERROR("Cannot resolve application directory for '{}'.", app_path);
        return {};
    }
    return device::construct_emulated_path(io.device_paths.app0_device, io.device_paths.app0, vita_fs_path);
}

static std::optional<fs::path> appmeta_resource_path(const fs::path &vita_fs_path, const std::string &app_path,
    const fs::path &relative, const std::string &title_id) {
    if (title_id.empty() || app_path != "ux0:app/" + title_id || relative.has_root_path())
        return std::nullopt;
    auto part = relative.begin();
    if (part == relative.end() || *part++ != "sce_sys" || part == relative.end())
        return std::nullopt;
    const auto category = *part++;
    if (category == "icon0.png" || category == "pic0.png" || category == "param.sfo" || category == "param2.sfo") {
        if (part != relative.end())
            return std::nullopt;
    } else if (category == "retail") {
        if (part == relative.end() || *part++ != "livearea")
            return std::nullopt;
    } else if (category != "livearea") {
        return std::nullopt;
    }
    if (title_id.size() > 32 || !std::all_of(title_id.begin(), title_id.end(), [](unsigned char ch) {
            return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
        }))
        return fs::path{};
    const auto ux0 = vita_fs_path / "ux0";
    const auto parent = ux0 / "appmeta";
    const auto root = parent / title_id;
    std::error_code error;
    const auto status = fs::symlink_status(root, error);
    if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status)))
        return std::nullopt;
    if (error || !is_plain_component(ux0) || !is_plain_component(parent) || !is_plain_component(root) || !fs::is_directory(status)) {
        LOG_ERROR("Cannot resolve invalid Appmeta directory for '{}'", title_id);
        return fs::path{};
    }
    fs::path result = root;
    for (auto component = ++relative.begin(); component != relative.end(); ++component) {
        if (*component == "." || *component == ".." || component->empty()) {
            LOG_ERROR("Invalid Appmeta resource path for '{}'", title_id);
            return fs::path{};
        }
        result /= *component;
        const auto component_status = fs::symlink_status(result, error);
        if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(component_status))) {
            error.clear();
            continue;
        }
        if (error || !is_plain_component(result)) {
            LOG_ERROR("Cannot resolve Appmeta resource for '{}'", title_id);
            return fs::path{};
        }
    }
    return result;
}

fs::path resolve_app_path(const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path,
    const std::string &title_id, bool use_appmeta) {
    IOState io{};
    io.app_path = app_path;
    io.title_id = title_id.empty() ? fs::path(app_path).filename().string() : title_id;
    if (use_appmeta) {
        if (const auto appmeta = appmeta_resource_path(vita_fs_path, app_path, vfs_file_path, io.title_id)) {
            if (appmeta->empty())
                return {};
            bool protected_appmeta = false;
            if (!pfsmgr::has_appmeta_pfs(vita_fs_path / "ux0" / "appmeta" / io.title_id, protected_appmeta))
                return {};
            if (protected_appmeta) {
                try {
                    const pfsmgr::Layer layer(vita_fs_path / "ux0" / "appmeta" / io.title_id);
                    if (layer.read(appmeta->lexically_relative(vita_fs_path / "ux0" / "appmeta" / io.title_id)))
                        return {};
                } catch (const std::runtime_error &error) {
                    LOG_ERROR("Cannot inspect protected appmeta resource '{}' for '{}': {}", vfs_file_path, io.title_id, error.what());
                    return {};
                }
            } else if (fs::is_regular_file(*appmeta)) {
                return *appmeta;
            }
        }
    }
#ifndef _WIN32
    io.case_isens_find_enabled = true;
#endif
    init_device_paths(io, vita_fs_path);
    const auto path = "app0:/" + vfs_file_path.generic_string();
    return expand_path(io, path.c_str(), vita_fs_path);
}

bool read_app_file(FileBuffer &buf, const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path, const std::string &title_id) {
    const auto id = title_id.empty() ? fs::path(app_path).filename().string() : title_id;
    if (const auto appmeta = appmeta_resource_path(vita_fs_path, app_path, vfs_file_path, id)) {
        if (appmeta->empty())
            return false;
        const auto root = vita_fs_path / "ux0" / "appmeta" / id;
        bool protected_appmeta = false;
        if (!pfsmgr::has_appmeta_pfs(root, protected_appmeta))
            return false;
        try {
            if (protected_appmeta) {
                const pfsmgr::Layer layer(root);
                auto data = layer.read(appmeta->lexically_relative(root));
                if (data) {
                    buf = std::move(*data);
                    return true;
                }
            } else if (fs_utils::read_data(*appmeta, buf)) {
                return true;
            }
        } catch (const std::runtime_error &error) {
            LOG_ERROR("Cannot read protected appmeta resource '{}' for '{}': {}", vfs_file_path, id, error.what());
            return false;
        }
    }
    return fs_utils::read_data(resolve_app_path(vita_fs_path, app_path, vfs_file_path, title_id), buf);
}

bool app_dir_has_entries(const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_dir_path, const std::string &title_id) {
    IOState io{};
    io.app_path = app_path;
    io.title_id = title_id.empty() ? fs::path(app_path).filename().string() : title_id;
#ifndef _WIN32
    io.case_isens_find_enabled = true;
#endif
    init_device_paths(io, vita_fs_path);
    const auto path = "app0:/" + vfs_dir_path.generic_string();
    for (const auto &candidate : resolve_overlay_paths(io, path.c_str(), vita_fs_path, false, 0, 0xFF, true)) {
        const auto host = find_host_path(io, expand_unresolved_path(io, candidate.c_str(), vita_fs_path));
        if (!fs::exists(host))
            continue;
        if (!fs::is_directory(host))
            return false;
        if (!fs::is_empty(host))
            return true;
    }
    return false;
}

SceSize get_directory_used_size(const VitaIoDevice device, const std::string &vfs_path, const fs::path &vita_fs_path) {
    const auto emuenv_path = device::construct_emulated_path(device, vfs_path, vita_fs_path);

    SceSize total_size = 0;
    for (const auto &entry : fs::recursive_directory_iterator(emuenv_path)) {
        if (fs::is_regular_file(entry.path()))
            total_size += fs::file_size(entry.path());
    }

    return total_size;
}

} // namespace vfs

// ****************************
// * End utility functions *
// ****************************

static bool is_valid_output_path(const VitaIoDevice device) {
    return !(device == VitaIoDevice::savedata0 || device == VitaIoDevice::savedata1 || device == VitaIoDevice::app0
        || device == VitaIoDevice::_INVALID || device == VitaIoDevice::addcont0 || device == VitaIoDevice::cache0 || device == VitaIoDevice::tty0
        || device == VitaIoDevice::tty1 || device == VitaIoDevice::tty2 || device == VitaIoDevice::tty3
        || device == VitaIoDevice::music0 || device == VitaIoDevice::photo0 || device == VitaIoDevice::video0
        || device == VitaIoDevice::memory || device == VitaIoDevice::attach0 || device == VitaIoDevice::checkout0
        || device == VitaIoDevice::friend0 || device == VitaIoDevice::near0 || device == VitaIoDevice::psnmsg0
        || device == VitaIoDevice::sqlite0 || device == VitaIoDevice::webbrowser0);
}

bool init(IOState &io, const fs::path &cache_path, const fs::path &log_path, const fs::path &vita_fs_path, bool redirect_stdio) {
    {
        const std::lock_guard lock(io.async_mutex);
        io.async_stopping = false;
    }
    // Iterate through the entire list of devices and create the subdirectories if they do not exist
    boost::mp11::mp_for_each<boost::describe::describe_enumerators<VitaIoDevice>>([&vita_fs_path](auto i) {
        if (is_valid_output_path(i.value))
            fs::create_directories(vita_fs_path / i.name);
    });

    const fs::path ux0{ vita_fs_path / "ux0" };
    const fs::path uma0{ vita_fs_path / "uma0" };
    const fs::path vd0{ vita_fs_path / "vd0" };

    fs::create_directories(ux0 / "data");
    // The memory: work directory is volatile across emulator sessions.
    fs::remove_all(ux0 / "data" / "memory");
    fs::create_directories(ux0 / "data" / "memory");
    fs::create_directories(ux0 / "app");
    fs::create_directories(ux0 / "music");
    fs::create_directories(ux0 / "picture" / "ALL");
    fs::create_directories(ux0 / "picture" / "CAMERA");
    fs::create_directories(ux0 / "theme");
    fs::create_directories(ux0 / "video");
    fs::create_directories(ux0 / "user");
    fs::create_directories(uma0 / "data");
    fs::create_directories(vd0 / "registry");
    fs::create_directories(vd0 / "network");

    fs::create_directories(cache_path / "shaders");
    fs::create_directory(log_path / "shaderlog");
    fs::create_directory(log_path / "texturelog");

    io.redirect_stdio = redirect_stdio;

#ifndef _WIN32
    io.case_isens_find_enabled = true;
#endif

    return true;
}

void io_deinit(IOState &io) {
    decltype(io.async_requests) pending;
    {
        const std::lock_guard lock(io.async_mutex);
        io.async_stopping = true;
        pending.swap(io.async_requests);
    }
    pending.clear();
    const std::lock_guard savedata_lock(io.savedata_mutex);

    {
        const std::lock_guard files_lock(io.fd_mutex);
        std::erase_if(io.std_files, [](const auto &entry) { return !entry.second->is_shell_file(); });
        std::erase_if(io.dir_entries, [](const auto &entry) { return !entry.second->is_shell_directory(); });
        io.tty_files.clear();
        if (io.std_files.empty() && io.dir_entries.empty())
            io.next_fd = 0;
    }

    io.device_paths = {};
    io.addcont.clear();
    io.content_id.clear();
    io.savedata.clear();
    io.safe_memory_cache.reset();
    io.safe_memory_cache_file_exists = false;
    io.title_id.clear();
    io.app_path.clear();

    io.cachemap.clear();

    {
        std::lock_guard lock(io.appmeta_mutex);
        std::erase_if(io.virtual_pfs_mounts, [](const auto &entry) { return entry.first.type != vfs::MountType::ThemeData; });
        io.protected_pfs_accesses.clear();
    }

    {
        std::lock_guard<std::mutex> lock(io.overlay_mutex);
        io.overlays.clear();
        io.next_overlay_id = 1;
        io.app_overlay_id = -1;
    }
}

static void init_savedata_device_path(IOState &io) {
    io.device_paths.savedata0 = io.app_path == "vs0:vsh/shell" || io.savedata.empty()
        ? std::string{}
        : "user/" + io.user_id + "/savedata/" + io.savedata;
}

void init_device_paths(IOState &io, const fs::path &vita_fs_path) {
    io.device_paths.user_id = io.user_id;
    const auto app_device = device::get_device(io.app_path);
    init_savedata_device_path(io);
    if (!io.app_path.empty() && app_device != VitaIoDevice::_INVALID && app_device != VitaIoDevice::app0) {
        io.device_paths.app0_device = app_device;
        io.device_paths.app0 = device::remove_device_from_path(io.app_path, app_device);
    } else if (!io.app_path.empty() && app_device == VitaIoDevice::_INVALID && io.app_path.find(':') == std::string::npos) {
        io.device_paths.app0_device = VitaIoDevice::ux0;
        io.device_paths.app0 = "app/" + io.app_path;
    } else {
        LOG_ERROR("Cannot mount app0 for invalid application path '{}'.", io.app_path);
        io.device_paths.app0_device = VitaIoDevice::_INVALID;
        io.device_paths.app0.clear();
    }
    io.device_paths.addcont0 = "addcont/" + io.addcont;
    io.device_paths.cache0.clear();
    {
        std::lock_guard<std::mutex> lock(io.overlay_mutex);
        std::erase_if(io.overlays, [&](const FiosOverlay &overlay) { return overlay.id == io.app_overlay_id; });
        io.app_overlay_id = -1;
    }
    if (app_device != VitaIoDevice::vs0 && !io.title_id.empty() && fs::is_directory(vita_fs_path / "ux0" / "patch" / io.title_id)) {
        SceFiosProcessOverlay overlay{};
        overlay.type = SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT;
        overlay.order = 0x82;
        const auto src = "ux0:/patch/" + io.title_id + "/";
        if (src.size() >= sizeof(overlay.src)) {
            LOG_ERROR("Cannot mount update for '{}': path is too long", io.title_id);
            return;
        }
        std::strcpy(overlay.dst, "app0:/");
        std::memcpy(overlay.src, src.c_str(), src.size() + 1);
        io.app_overlay_id = create_overlay(io, &overlay);
    }
}

bool init_savedata_app_path(IOState &io, const fs::path &vita_fs_path, const std::function<pfsmgr::OpenPsId()> &open_psid_provider) {
    init_savedata_device_path(io);
    if (io.device_paths.savedata0.empty()) {
        LOG_ERROR("Cannot initialize savedata for '{}' without a savedata device path", io.app_path);
        return false;
    }
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const fs::path user_id_path{ vita_fs_path / "ux0" / "user" / io.user_id };
    const fs::path savedata_path{ user_id_path / "savedata" };
    const fs::path savedata_game_path{ savedata_path / io.savedata };
    if (io.savedata.empty() || io.savedata == "." || io.savedata == ".." || io.savedata.find_first_of("\\/:") != std::string::npos) {
        LOG_ERROR("Cannot initialize savedata for '{}' with an invalid savedata identifier", io.app_path);
        return false;
    }

    try {
        pfsmgr::recover_savedata_migration(savedata_game_path);
        const auto status = fs::symlink_status(savedata_game_path);
        if (fs::exists(status)) {
            const auto journal = savedata_game_path / "sce_pfs" / ".vita3k-transaction";
            if (fs::exists(fs::symlink_status(journal))) {
                static_cast<void>(pfsmgr::PfsSession{ savedata_game_path });
                LOG_INFO("Recovered interrupted protected savedata transaction for '{}'", io.title_id);
            }
        }
        if (!fs::exists(status)) {
            fs::create_directories(savedata_path);
            const auto open_psid = open_psid_provider();
            pfsmgr::create_savedata(savedata_game_path, { io.savedata, io.title_id, open_psid, {} });
            LOG_INFO("Created protected savedata for '{}' using the configured OpenPSID", io.title_id);
        } else if (pfsmgr::migrate_savedata(savedata_game_path, io.title_id, open_psid_provider)) {
            LOG_INFO("Migrated legacy savedata '{}' into protected PFS storage", io.title_id);
        }
    } catch (const fs::filesystem_error &error) {
        LOG_ERROR("Cannot initialize protected savedata '{}': {}", savedata_game_path, error.what());
        return false;
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot initialize protected savedata '{}': {}", savedata_game_path, error.what());
        return false;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot create protected savedata '{}': out of memory", savedata_game_path);
        return false;
    }

    for (const auto *name : { "files.db", "unicv.db", "icv.db" }) {
        const auto metadata = savedata_game_path / "sce_pfs" / name;
        std::error_code error;
        const auto status = fs::symlink_status(metadata, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect savedata PFS metadata '{}': {}", metadata, error.message());
            return false;
        }
        if (!error && fs::exists(status)) {
            try {
                const auto name = vfs::allocate_mount_name("gp");
                if (name.empty())
                    return false;
                auto access = std::make_shared<SavedataAccess>();
                access->mount_name = name;
                const auto journal = savedata_game_path / "sce_pfs" / ".vita3k-transaction";
                if (fs::exists(fs::symlink_status(journal)))
                    access->store_session(std::make_shared<pfsmgr::PfsSession>(savedata_game_path));
                if (!io.mounts.mount_savedata_directory(name, savedata_game_path))
                    return false;
                std::lock_guard lock(io.appmeta_mutex);
                const vfs::MountKey key{ vfs::MountType::SaveData, "savedata0:" };
                try {
                    if (!io.virtual_pfs_mounts.emplace(key, name).second) {
                        if (!io.mounts.unmount_directory(name))
                            LOG_ERROR("Cannot roll back duplicate savedata pseudo-drive '{}'", name);
                        return false;
                    }
                    if (!io.protected_pfs_accesses.emplace(key, std::move(access)).second) {
                        io.virtual_pfs_mounts.erase(key);
                        if (!io.mounts.unmount_directory(name))
                            LOG_ERROR("Cannot roll back savedata pseudo-drive '{}'", name);
                        return false;
                    }
                } catch (const std::exception &error) {
                    io.virtual_pfs_mounts.erase(key);
                    if (!io.mounts.unmount_directory(name))
                        LOG_ERROR("Cannot roll back savedata pseudo-drive '{}'", name);
                    LOG_ERROR("Cannot register protected savedata mount: {}", error.what());
                    return false;
                }
                LOG_WARN("Mounted protected savedata '{}' (AppUtil writes are experimental)", savedata_game_path);
                return true;
            } catch (const std::runtime_error &mount_error) {
                LOG_ERROR("Cannot mount protected savedata '{}': {}", savedata_game_path, mount_error.what());
                return false;
            }
        }
    }

    return true;
}

template <typename Mutation>
static int mutate_protected_pfs(IOState &io, const std::shared_ptr<SavedataAccess> &access, Mutation &&mutation) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    std::optional<vfs::MountedDirectory> mount;
    std::string name;
    {
        const std::lock_guard lock(io.appmeta_mutex);
        name = access ? access->mount_name : std::string{};
        if (!name.empty())
            mount = io.mounts.get_directory(name);
    }
    if (!access || !mount) {
        LOG_ERROR("Protected PFS mount is unavailable");
        return SCE_ERROR_ERRNO_EBADFD;
    }
    std::shared_ptr<pfsmgr::PfsSession> session;
    bool mutation_completed = false;
    try {
        if (access->needs_recovery.load())
            throw std::runtime_error("PFS requires recovery; restart the application");
        std::error_code ec;
        if (fs::canonical(mount->source, ec) != mount->canonical_source || ec)
            throw std::runtime_error("PFS mount path changed");
        session = access->load_session();
        if (!session) {
            session = std::make_shared<pfsmgr::PfsSession>(mount->source);
            access->store_session(session);
        }
        io.safe_memory_cache.reset();
        io.safe_memory_cache_file_exists = false;
        access->needs_recovery.store(true);
        mutation(*session);
        mutation_completed = true;
        if (!io.mounts.refresh_savedata_directory(name))
            return SCE_ERROR_ERRNO_EIO;
        access->needs_recovery.store(false);
        return 0;
    } catch (const std::runtime_error &error) {
        if (!mutation_completed && session && session->is_usable()) {
            if (io.mounts.refresh_savedata_directory(name))
                access->needs_recovery.store(false);
        }
        LOG_ERROR("Protected PFS mutation failed: {}", error.what());
        return SCE_ERROR_ERRNO_EIO;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Protected PFS mutation ran out of memory");
        return SCE_ERROR_ERRNO_ENOMEM;
    }
}

static std::shared_ptr<SavedataAccess> get_savedata_access(IOState &io) {
    const std::lock_guard lock(io.appmeta_mutex);
    const auto access = io.protected_pfs_accesses.find({ vfs::MountType::SaveData, "savedata0:" });
    return access == io.protected_pfs_accesses.end() ? nullptr : access->second;
}

template <typename Mutation>
static int mutate_protected_savedata(IOState &io, Mutation &&mutation) {
    return mutate_protected_pfs(io, get_savedata_access(io), std::forward<Mutation>(mutation));
}

int create_protected_savedata_directories(IOState &io, const fs::path &relative_path) {
    return mutate_protected_savedata(io, [&](pfsmgr::PfsSession &session) { session.create_directories(relative_path); });
}

int write_protected_savedata(IOState &io, const fs::path &relative_path, uint64_t offset,
    std::span<const uint8_t> data, std::optional<uint64_t> truncate_size) {
    return mutate_protected_savedata(io, [&](pfsmgr::PfsSession &session) {
        session.write(relative_path, offset, data, true, false, truncate_size);
    });
}

static int remove_protected_pfs_entry(IOState &io, const std::shared_ptr<SavedataAccess> &access, const fs::path &relative_path) {
    bool removed = false;
    const int result = mutate_protected_pfs(io, access, [&](pfsmgr::PfsSession &session) { removed = session.remove(relative_path); });
    if (result < 0)
        return result;
    return removed ? 0 : SCE_ERROR_ERRNO_ENOENT;
}

int remove_protected_savedata(IOState &io, const fs::path &relative_path) {
    return remove_protected_pfs_entry(io, get_savedata_access(io), relative_path);
}

static int remove_protected_pfs_file(IOState &io, const std::shared_ptr<SavedataAccess> &access, const fs::path &relative_path) {
    return remove_protected_pfs_entry(io, access, relative_path);
}

static int rename_protected_pfs_file(IOState &io, const std::shared_ptr<SavedataAccess> &access,
    const fs::path &old_path, const fs::path &new_path) {
    return mutate_protected_pfs(io, access, [&](pfsmgr::PfsSession &session) { session.rename(old_path, new_path); });
}

static bool protected_pfs_relative_path(IOState &io, std::string_view path, fs::path &relative,
    std::shared_ptr<SavedataAccess> &access) {
    return vfs::protected_mount_relative_path(io, path, relative, access);
}

static int write_protected_savedata_file(IOState &io, const std::shared_ptr<SavedataAccess> &access,
    const fs::path &relative_path, uint64_t offset,
    std::span<const uint8_t> data, bool append, uint64_t &end_offset, std::optional<uint64_t> truncate_size = std::nullopt) {
    if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        return SCE_ERROR_ERRNO_EIO;

    uint64_t result_offset = offset;
    const auto result = mutate_protected_pfs(io, access, [&](pfsmgr::PfsSession &session) {
        result_offset = session.write(relative_path, offset, data, true, append, truncate_size);
    });
    if (result != 0)
        return result;

    end_offset = result_offset;
    return static_cast<int>(data.size());
}

static int truncate_protected_savedata_file(IOState &io, const std::shared_ptr<SavedataAccess> &access,
    const fs::path &relative_path, uint64_t length) {
    return mutate_protected_pfs(io, access, [&](pfsmgr::PfsSession &session) { session.truncate(relative_path, length); });
}

namespace {
constexpr size_t slot_count = 256;
constexpr size_t slot_header_size = 0x400;
constexpr size_t slot_block_size = 0x400;
constexpr size_t slot_io_block_size = 0x8000;
constexpr size_t legacy_slot_size = 844;
constexpr size_t slot_payload_size = slot_header_size + slot_count * slot_block_size;
constexpr size_t slot_file_size = ((slot_payload_size + slot_io_block_size - 1) / slot_io_block_size) * slot_io_block_size;
constexpr std::array<uint8_t, 10> slot_header{ 'S', 'D', 'S', 'L', 0, 0, 0, 0, 0, 1 };

enum class SlotFileResult { Missing,
    Found,
    Error };

// The legacy parameters are opaque here; IO need not depend on AppUtil types.
template <typename Reader>
int prepare_savedata_slots(Reader &&read, std::vector<uint8_t> &data, bool &create) {
    std::vector<uint8_t> contents;
    const auto existing = read(fs::path("sce_sys") / "sdslot.dat", slot_file_size, contents);
    if (existing == SlotFileResult::Error)
        return SCE_ERROR_ERRNO_EIO;
    if (existing == SlotFileResult::Found) {
        if (contents.size() != slot_file_size || !std::equal(slot_header.begin(), slot_header.end(), contents.begin())) {
            LOG_ERROR("Invalid savedata slot header, count, or file size; leaving it unchanged");
            return SCE_ERROR_ERRNO_EIO;
        }
        create = false;
        return 0;
    }

    data.assign(slot_file_size, 0);
    std::copy(slot_header.begin(), slot_header.end(), data.begin());
    for (size_t i = 0; i < slot_count; ++i) {
        contents.clear();
        const auto result = read(fs::path("SlotParam_" + std::to_string(i) + ".bin"), legacy_slot_size, contents);
        if (result == SlotFileResult::Error || (result == SlotFileResult::Found && contents.size() != legacy_slot_size)) {
            LOG_ERROR("Cannot migrate legacy savedata slot {}; leaving savedata unchanged", i);
            return SCE_ERROR_ERRNO_EIO;
        }
        if (result == SlotFileResult::Found) {
            data[0x200 + i] = 1;
            std::copy(contents.begin(), contents.end(), data.begin() + slot_header_size + i * slot_block_size);
        }
    }
    create = true;
    return 0;
}

SlotFileResult read_plain_slot_file(const fs::path &path, size_t expected_size, std::vector<uint8_t> &contents) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status)))
        return SlotFileResult::Missing;
    const auto actual_size = fs::file_size(path, ec);
    const bool unpadded_slot_file = expected_size == slot_file_size && actual_size == slot_payload_size;
    const bool valid_size = actual_size == expected_size || unpadded_slot_file;
    if (ec || !fs::is_regular_file(status) || !is_plain_component(path) || !valid_size) {
        LOG_ERROR("Cannot inspect savedata slot file '{}': {}", path, ec ? ec.message() : "invalid file or size");
        return SlotFileResult::Error;
    }
    contents.assign(expected_size, 0);
    std::ifstream input(path, std::ios::binary);
    if (!input.read(reinterpret_cast<char *>(contents.data()), static_cast<std::streamsize>(actual_size))) {
        LOG_ERROR("Cannot read savedata slot file '{}'", path);
        return SlotFileResult::Error;
    }
    return SlotFileResult::Found;
}

struct SlotTempDirectory {
    fs::path path;
    ~SlotTempDirectory() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(path / "sdslot.dat", ec);
            LOG_WARN_IF(ec, "Cannot remove temporary savedata slot file '{}': {}", path / "sdslot.dat", ec.message());
            ec.clear();
            fs::remove(path, ec);
            LOG_WARN_IF(ec, "Cannot remove temporary savedata slot directory '{}': {}", path, ec.message());
        }
    }
};
} // namespace

int initialize_savedata_slots(IOState &io, const fs::path &vita_fs_path) try {
    const std::lock_guard lock(io.savedata_mutex);
    bool protected_savedata;
    std::optional<vfs::MountedDirectory> savedata_mount;
    {
        const std::lock_guard mount_lock(io.appmeta_mutex);
        const auto alias = io.virtual_pfs_mounts.find({ vfs::MountType::SaveData, "savedata0:" });
        protected_savedata = alias != io.virtual_pfs_mounts.end();
        if (protected_savedata)
            savedata_mount = io.mounts.get_directory(alias->second);
    }

    if (protected_savedata) {
        if (!savedata_mount) {
            LOG_ERROR("Cannot initialize savedata slots: protected savedata mount is unavailable");
            return SCE_ERROR_ERRNO_EBADFD;
        }
        int result = 0;
        const int mutation_result = mutate_protected_savedata(io, [&](pfsmgr::PfsSession &session) {
            std::unordered_set<std::string> host_names;
            for (const auto &entry : fs::directory_iterator(savedata_mount->source))
                host_names.insert(string_utils::tolower(fs_utils::path_to_utf8(entry.path().filename())));
            std::vector<uint8_t> data;
            bool create = false;
            result = prepare_savedata_slots([&](const fs::path &path, size_t expected, std::vector<uint8_t> &contents) {
                auto file = session.read(path);
                if (!file) {
                    if (path.parent_path().empty() && host_names.contains(string_utils::tolower(fs_utils::path_to_utf8(path)))) {
                        LOG_ERROR("Untracked legacy savedata file '{}' cannot be migrated safely", path);
                        return SlotFileResult::Error;
                    }
                    return SlotFileResult::Missing;
                }
                const bool unpadded_slot_file = expected == slot_file_size && file->size() == slot_payload_size;
                if (file->size() != expected && !unpadded_slot_file)
                    return SlotFileResult::Error;
                if (unpadded_slot_file)
                    file->resize(expected, 0);
                contents = std::move(*file);
                return SlotFileResult::Found;
            },
                data, create);
            if (result == 0 && create) {
                session.create_directories("sce_sys");
                session.write(fs::path("sce_sys") / "sdslot.dat", 0, data, true, false, data.size());
            }
        });
        return mutation_result != 0 ? mutation_result : result;
    }

    const fs::path relative = fs_utils::utf8_to_path(io.device_paths.savedata0);
    if (vita_fs_path.empty() || relative.empty() || relative.has_root_path()) {
        LOG_ERROR("Cannot initialize savedata slots: savedata0 is not configured");
        return SCE_ERROR_ERRNO_EBADFD;
    }
    for (const auto &part : relative) {
        if (part.empty() || part == "." || part == ".." || part.native().find(fs::path(":").native()) != fs::path::string_type::npos) {
            LOG_ERROR("Cannot initialize savedata slots: invalid savedata0 path");
            return SCE_ERROR_ERRNO_EBADFD;
        }
    }
    std::error_code ec;
    auto root = vita_fs_path;
    for (const auto &part : fs::path("ux0") / relative) {
        root /= part;
        if (!is_plain_component(root) || !fs::is_directory(fs::symlink_status(root, ec)) || ec) {
            LOG_ERROR("Cannot initialize savedata slots: savedata0 directory is unavailable or unsafe: {}", root);
            return SCE_ERROR_ERRNO_EBADFD;
        }
    }
    const auto pfs_status = fs::symlink_status(root / "sce_pfs", ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        LOG_ERROR("Cannot inspect savedata PFS metadata: {}", ec.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    if (!ec && fs::exists(pfs_status)) {
        const auto pfs = root / "sce_pfs";
        if (!fs::is_directory(pfs_status) || !is_plain_component(pfs)) {
            LOG_ERROR("Cannot inspect savedata PFS directory safely");
            return SCE_ERROR_ERRNO_EIO;
        }
        for (const auto *name : { "files.db", "unicv.db", "icv.db" }) {
            ec.clear();
            const auto status = fs::symlink_status(pfs / name, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                LOG_ERROR("Cannot inspect savedata PFS metadata: {}", ec.message());
                return SCE_ERROR_ERRNO_EIO;
            }
            if (!ec && fs::exists(status)) {
                LOG_ERROR("Cannot initialize savedata slots: protected savedata is not mounted");
                return SCE_ERROR_ERRNO_EBADFD;
            }
        }
    }
    ec.clear();
    const auto sys = root / "sce_sys";
    const auto sys_status = fs::symlink_status(sys, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        LOG_ERROR("Cannot inspect savedata system directory: {}", ec.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    if (!ec && fs::exists(sys_status) && (!fs::is_directory(sys_status) || !is_plain_component(sys))) {
        LOG_ERROR("Invalid savedata system directory");
        return SCE_ERROR_ERRNO_EIO;
    }
    std::vector<uint8_t> data;
    bool create = false;
    const int result = prepare_savedata_slots([&](const fs::path &path, size_t expected, std::vector<uint8_t> &contents) {
        return read_plain_slot_file(root / path, expected, contents);
    },
        data, create);
    if (result != 0 || !create)
        return result;

    ec.clear();
    fs::create_directory(sys, ec);
    if (ec || !fs::is_directory(fs::symlink_status(sys, ec)) || ec || !is_plain_component(sys)) {
        LOG_ERROR("Cannot create savedata system directory: {}", ec.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    SlotTempDirectory temporary;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned int attempt = 0; attempt < 1024; ++attempt) {
        const auto candidate = sys / (".vita3k-slot-init-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            temporary.path = candidate;
            break;
        }
        if (ec && ec != std::errc::file_exists)
            break;
    }
    if (temporary.path.empty()) {
        LOG_ERROR("Cannot reserve savedata slot staging directory: {}", ec.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    const auto staged = temporary.path / "sdslot.dat";
    std::ofstream output(staged, std::ios::binary | std::ios::out);
    output.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    output.close();
    if (!output) {
        LOG_ERROR("Cannot write savedata slot staging file");
        return SCE_ERROR_ERRNO_EIO;
    }
    // A hard link publishes atomically without replacing a concurrently created file.
    fs::create_hard_link(staged, sys / "sdslot.dat", ec);
    if (ec) {
        LOG_ERROR("Cannot publish savedata slots without replacing an existing file: {}", ec.message());
        return ec == std::errc::file_exists ? SCE_ERROR_ERRNO_EEXIST : SCE_ERROR_ERRNO_EIO;
    }
    return 0;
} catch (const std::bad_alloc &) {
    LOG_ERROR("Cannot initialize savedata slots: out of memory");
    return SCE_ERROR_ERRNO_ENOMEM;
} catch (const fs::filesystem_error &error) {
    LOG_ERROR("Cannot initialize savedata slots: {}", error.what());
    return SCE_ERROR_ERRNO_EIO;
}

bool find_case_isens_path(IOState &io, VitaIoDevice &device, const fs::path &translated_path, const fs::path &system_path) {
    std::string final_path{};

    switch (device) {
    case VitaIoDevice::app0: {
        std::string app_id = translated_path.string().substr(0, 14);
        final_path = system_path.string().substr(0, system_path.string().find(app_id)) + app_id;
        break;
    }
    case VitaIoDevice::addcont0: {
        std::string addcont_id = translated_path.string().substr(0, 18);
        final_path = system_path.string().substr(0, system_path.string().find(addcont_id)) + addcont_id;
        break;
    }
    case VitaIoDevice::vs0: {
        // This only works if ALL the parent folders of the path are the correct case or are in a case insensitive fs
        // Only the file's name is searched for, not the parent folders
        final_path = system_path.string().substr(0, system_path.string().find_last_of('/'));
        break;
    }
    default: {
        return false;
    }
    }

    if (!fs::exists(final_path))
        return false;

    for (const auto &file : fs::recursive_directory_iterator(final_path)) {
        io.cachemap.emplace(string_utils::tolower(file.path().string()), file.path().string());
    }

    return true;
}

fs::path find_in_cache(IOState &io, const std::string &system_path) {
    const auto find_path = io.cachemap.find(system_path);

    if (find_path != io.cachemap.end()) {
        return fs::path{ find_path->second.c_str() };
    } else {
        return fs::path{};
    }
}

std::string translate_path(const char *path, VitaIoDevice &device, const IOState::DevicePaths &device_paths) {
    auto relative_path = device::remove_duplicate_device(path, device);

    // replace invalid slashes with proper forward slash
    string_utils::replace(relative_path, "\\", "/");
    string_utils::replace(relative_path, "/./", "/");
    string_utils::replace(relative_path, "//", "/");
    // TODO: Handle dot-dot paths

    switch (device) {
    case VitaIoDevice::savedata0: // Redirect savedata0: to ux0:user/00/savedata/<title_id>
    case VitaIoDevice::savedata1: {
        if (device_paths.savedata0.empty())
            return {};
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.savedata0);
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::app0: {
        if (device_paths.app0_device == VitaIoDevice::_INVALID || device_paths.app0.empty())
            return {};
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.app0);
        device = device_paths.app0_device;
        break;
    }
    case VitaIoDevice::addcont0: { // Redirect addcont0: to ux0:addcont/<title_id>
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.addcont0);
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::cache0: { // Redirect cache0: to ux0:cache/<title_id>
        if (device_paths.cache0.empty())
            return std::string{};
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.cache0);
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::friend0:
    case VitaIoDevice::psnmsg0:
    case VitaIoDevice::near0: {
        const char *directory = device == VitaIoDevice::friend0 ? "psnfriend" : device == VitaIoDevice::psnmsg0 ? "psnmsg"
                                                                                                                : "near";
        relative_path = device::remove_device_from_path(relative_path, device, "user/" + device_paths.user_id + "/" + directory);
        device = VitaIoDevice::ur0;
        break;
    }
    case VitaIoDevice::sqlite0:
    case VitaIoDevice::attach0:
    case VitaIoDevice::checkout0:
    case VitaIoDevice::webbrowser0: {
        const char *directory = device == VitaIoDevice::sqlite0 ? "sqlite" : device == VitaIoDevice::attach0 ? "attach"
            : device == VitaIoDevice::checkout0                                                              ? "checkout"
                                                                                                             : "webbrowser";
        relative_path = device::remove_device_from_path(relative_path, device, std::string("temp/") + directory);
        device = VitaIoDevice::ur0;
        break;
    }
    case VitaIoDevice::music0: { // Redirect music0: to ux0:music
        relative_path = device::remove_device_from_path(relative_path, device, "music");
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::photo0: { // Redirect photo0: to ux0:picture
        relative_path = device::remove_device_from_path(relative_path, device, "picture");
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::memory: { // Redirect memory: to ux0:data/memory
        relative_path = device::remove_device_from_path(relative_path, device, "data/memory");
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::video0: { // Redirect video0: to ux0:video
        relative_path = device::remove_device_from_path(relative_path, device, "video");
        device = VitaIoDevice::ux0;
        break;
    }

    case VitaIoDevice::host0:
    case VitaIoDevice::gro0:
    case VitaIoDevice::grw0:
    case VitaIoDevice::imc0:
    case VitaIoDevice::os0:
    case VitaIoDevice::pd0:
    case VitaIoDevice::sa0:
    case VitaIoDevice::sd0:
    case VitaIoDevice::tm0:
    case VitaIoDevice::ud0:
    case VitaIoDevice::uma0:
    case VitaIoDevice::ur0:
    case VitaIoDevice::ux0:
    case VitaIoDevice::vd0:
    case VitaIoDevice::vs0:
    case VitaIoDevice::xmc0: {
        relative_path = device::remove_device_from_path(relative_path, device);
        break;
    }
    case VitaIoDevice::tty0:
    case VitaIoDevice::tty1:
    case VitaIoDevice::tty2:
    case VitaIoDevice::tty3: {
        return std::string{};
    }
    default: {
        LOG_CRITICAL_IF(relative_path.contains(':'), "Unknown device with path {} used. Report this to the developers!", relative_path);
        return std::string{};
    }
    }

    // If the path is empty, the request is the device itself
    if (relative_path.empty())
        return std::string{};

    if (relative_path.front() == '/' || relative_path.front() == '\\')
        relative_path.erase(0, 1);

    return relative_path;
}

static std::string resolve_trophy_relative_path(const IOState &io, const char *path) {
    if (!path || !*path || io.device_paths.trophy_relative_mount.empty()
        || device::get_device(path) != VitaIoDevice::_INVALID || std::string_view(path).find(':') != std::string_view::npos)
        return path ? path : "";

    fs::path relative_path(path);
    if (relative_path.is_absolute() || relative_path.has_root_name())
        return path;
    relative_path = relative_path.lexically_normal();
    if (relative_path.empty())
        return path;
    for (const auto &part : relative_path) {
        if (part == "..")
            return path;
    }

    return io.device_paths.trophy_relative_mount + "/" + fs_utils::path_to_utf8(relative_path);
}

static fs::path expand_unresolved_path(IOState &io, const char *path, const fs::path &vita_fs_path) {
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    if (is_appmeta_path(path))
        return appmeta_host_path(io, path);
    auto device = device::get_device(path);
    if (device == VitaIoDevice::_INVALID)
        return {};

    const auto translated_path = translate_path(path, device, io.device_paths);
    if ((device == VitaIoDevice::savedata0 || device == VitaIoDevice::savedata1) && io.device_paths.savedata0.empty())
        return {};
    return device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
}

static fs::path find_host_path(IOState &io, const fs::path &path) {
    if (!io.case_isens_find_enabled || fs::exists(path))
        return path;

    auto current = path.root_path();
    for (const auto &part : path.relative_path()) {
        const auto exact = current / part;
        if (fs::exists(exact)) {
            current = exact;
            continue;
        }
        if (!fs::is_directory(current))
            return path;
        const auto wanted = string_utils::tolower(fs_utils::path_to_utf8(part));
        bool found = false;
        for (const auto &entry : fs::directory_iterator(current)) {
            if (string_utils::tolower(fs_utils::path_to_utf8(entry.path().filename())) == wanted) {
                current = entry.path();
                found = true;
                break;
            }
        }
        if (!found)
            return path;
    }
    return current;
}

fs::path expand_path(IOState &io, const char *path, const fs::path &vita_fs_path) {
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    {
        std::lock_guard lock(io.appmeta_mutex);
        if (io.virtual_pfs_mounts.contains({ vfs::MountType::SaveData, "savedata0:" })
            && std::string_view(path).starts_with("savedata0:")) {
            LOG_WARN("Cannot expose protected savedata as a host path: '{}'", path);
            return {};
        }
    }
    if (is_appmeta_path(path)) {
        const auto host = appmeta_host_path(io, path);
        if (!host.empty()) {
            const auto resolved = game_data_layer(io, path, host);
            if (!resolved || (resolved->layer && resolved->layer->mode() == pfsmgr::Mode::Mode5 && resolved->scope == vfs::MountScope::Shell)) {
                LOG_WARN("Cannot expose protected appmeta as a host path: '{}'", path);
                return {};
            }
        }
        return host.empty() || overlaps_savedata_mount(io, host) ? fs::path{} : host;
    }
    const auto resolved = resolve_path(io, path, vita_fs_path);
    if (std::string_view(path).starts_with("addcont0:") && is_appmeta_path(resolved)) {
        const auto host = appmeta_host_path(io, resolved.c_str());
        if (host.empty())
            return {};
        const auto layer = game_data_layer(io, resolved.c_str(), host);
        if (!layer || layer->layer) {
            LOG_WARN("Cannot expose protected additional content as a host path: '{}'", path);
            return {};
        }
        return host;
    }
    const auto host = find_host_path(io, expand_unresolved_path(io, resolved.c_str(), vita_fs_path));
    return host.empty() || overlaps_savedata_mount(io, host) ? fs::path{} : host;
}

static std::shared_ptr<FileStats> find_file(const IOState &io, const SceUID fd) {
    std::lock_guard lock(io.fd_mutex);
    const auto file = io.std_files.find(fd);
    return file == io.std_files.end() ? nullptr : file->second;
}

static int host_open_error(const int error) {
    switch (error) {
    case ENOENT: return SCE_ERROR_ERRNO_ENOENT;
    case EACCES: return SCE_ERROR_ERRNO_EACCES;
    case EMFILE: return SCE_ERROR_ERRNO_EMFILE;
    case EEXIST: return SCE_ERROR_ERRNO_EEXIST;
    case ENOMEM: return SCE_ERROR_ERRNO_ENOMEM;
    case ENOSPC: return SCE_ERROR_ERRNO_ENOSPC;
    default: return SCE_ERROR_ERRNO_EIO;
    }
}

SceUID open_file(IOState &io, const char *path, const int flags, const fs::path &vita_fs_path, const char *export_name, bool quiet_missing_mount) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    if (is_appmeta_path(path)) {
        const std::string_view path_view(path);
        const auto colon = path_view.find(':');
        const bool trophy_mount = colon != std::string_view::npos && is_trophy_mount_name(path_view.substr(0, colon + 1));
        const bool app_data_mount = is_app_data_mount(io, path_view);
        const bool writable_trophy_mount = path_view.starts_with("trophy_sys0:") || path_view.starts_with("trophy_dat0:")
            || path_view.starts_with("trophy_dbk0:");
        fs::path protected_relative;
        std::shared_ptr<SavedataAccess> protected_access;
        const bool protected_pfs = protected_pfs_relative_path(io, path, protected_relative, protected_access);
        if (protected_pfs && protected_access->needs_recovery.load())
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        if ((can_write(flags) || (flags & SCE_O_TRUNC)) && !protected_pfs && !trophy_mount && !app_data_mount)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        if ((flags & SCE_O_TRUNC) && !can_write(flags))
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const auto host = appmeta_host_path(io, path, protected_pfs, writable_trophy_mount && (flags & SCE_O_CREAT));
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        std::error_code ec;
        bool exists = fs::exists(host, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", path, ec.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        ec.clear();
        bool regular_file = fs::is_regular_file(host, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", path, ec.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        auto resolved_layer = game_data_layer(io, path, host);
        if (!resolved_layer)
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

        if (!exists && writable_trophy_mount && (flags & SCE_O_CREAT) && !resolved_layer->layer) {
            std::ofstream created_file(host, std::ios::binary | std::ios::out);
            if (!created_file) {
                LOG_ERROR("Cannot create mounted trophy file '{}'", path);
                return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
        }

        if (protected_pfs) {
            if (!resolved_layer->layer)
                return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
            if (exists && (flags & SCE_O_CREAT) && (flags & SCE_O_EXCL))
                return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);

            bool changed = false;
            if (!regular_file) {
                if (exists || !(flags & SCE_O_CREAT))
                    return quiet_missing_mount ? SCE_ERROR_ERRNO_ENOENT : IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                uint64_t end_offset = 0;
                const int result = write_protected_savedata_file(io, protected_access, protected_relative, 0, {}, false, end_offset, 0);
                if (result < 0)
                    return result;
                changed = true;
            } else if (flags & SCE_O_TRUNC) {
                const int result = truncate_protected_savedata_file(io, protected_access, protected_relative, 0);
                if (result != 0)
                    return result;
                changed = true;
            }

            if (changed) {
                resolved_layer = game_data_layer(io, path, host);
                if (!resolved_layer || !resolved_layer->layer)
                    return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
        } else if (!regular_file && !(trophy_mount && !exists && (flags & SCE_O_CREAT))) {
            return quiet_missing_mount ? SCE_ERROR_ERRNO_ENOENT : IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }

        const auto &[layer, relative, lease, scope] = *resolved_layer;
        if (layer) {
            try {
                auto pfs_file = layer->open_file(relative);
                if (!pfs_file)
                    return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                auto file = std::make_shared<FileStats>(path, host, flags, std::move(pfs_file));
                if (protected_pfs)
                    file->set_savedata_access(protected_access, relative);
                file->hold_mount(lease);
                file->set_mount_scope(scope);
                const std::lock_guard lock(io.fd_mutex);
                const auto fd = io.next_fd++;
                io.std_files.emplace(fd, std::move(file));
                return fd;
            } catch (const std::runtime_error &error) {
                LOG_ERROR("Cannot open PFS file '{}': {}", path, error.what());
                return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
        }
        auto stream = create_file(host, flags);
        if (!stream)
            return IO_ERROR(host_open_error(errno));
        auto file = std::make_shared<FileStats>(path, path, host, flags, std::move(stream));
        file->hold_mount(lease);
        file->set_mount_scope(scope);
        SceUID fd;
        {
            const std::lock_guard lock(io.fd_mutex);
            fd = io.next_fd++;
            io.std_files.emplace(fd, std::move(file));
        }
        return fd;
    }

    auto device = device::get_device(path);
    auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    if ((device == VitaIoDevice::tty0) || (device == VitaIoDevice::tty1) || (device == VitaIoDevice::tty2) || (device == VitaIoDevice::tty3)) {
        assert(flags >= 0);

        auto tty_type = TTY_UNKNOWN;
        if (flags & SCE_O_RDONLY)
            tty_type |= TTY_IN;
        if (flags & SCE_O_WRONLY)
            tty_type |= TTY_OUT;

        SceUID fd;
        {
            std::lock_guard lock(io.fd_mutex);
            fd = io.next_fd++;
            io.tty_files.emplace(fd, tty_type);
        }

        LOG_TRACE_IF(log_file_op, "{}: Opening terminal {}:", export_name, device);
        return fd;
    }

    const auto resolved_path = resolve_path(io, path, vita_fs_path, can_write(flags));
    if (is_appmeta_path(resolved_path))
        return open_file(io, resolved_path.c_str(), flags, vita_fs_path, export_name, quiet_missing_mount);
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    auto system_path = find_host_path(io, device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio));
    if (overlaps_savedata_mount(io, system_path)) {
        LOG_ERROR("Refusing direct access to protected savedata path '{}'", path);
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }
    if (fs::is_directory(system_path)) {
        LOG_ERROR("Cannot open directory: {}", system_path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    // Do not allow any new files if they do not have a write flag.
    if (!fs::exists(system_path)) {
        if (!(flags & SCE_O_CREAT)) {
            if (io.case_isens_find_enabled) {
                // Attempt a case-insensitive file search.
                const auto original_system_path = system_path;
                const auto cached_path = find_in_cache(io, string_utils::tolower(system_path.string()));
                if (!cached_path.empty()) {
                    system_path = cached_path;
                    LOG_TRACE("Found cached filepath at {}", system_path);
                } else {
                    const bool path_found = find_case_isens_path(io, device_for_icase, translated_path, system_path);
                    system_path = find_in_cache(io, string_utils::tolower(system_path.string()));
                    if (!system_path.empty() && path_found) {
                        LOG_TRACE("Found file on case-sensitive filesystem at {}", system_path);
                    } else {
                        LOG_ERROR("Missing file at {} (target path: {})", original_system_path, path);
                        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                    }
                }
            } else {
                LOG_ERROR("Missing file at {} (target path: {})", system_path, path);
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            }
        } else {
            if (!fs::exists(system_path.parent_path())) {
                fs::create_directories(system_path.parent_path());
            }
            std::ofstream file(system_path);
        }
    }

    const auto normalized_path = device::construct_normalized_path(device, translated_path);

    auto stream = create_file(system_path, flags);
    if (!stream) {
        const int error = errno;
        LOG_ERROR("Failed to open file {} (target path: {}), host errno {}", system_path, path, error);
        return IO_ERROR(host_open_error(error));
    }

    auto file = std::make_shared<FileStats>(path, normalized_path, system_path, flags, std::move(stream));
    SceUID fd;
    {
        std::lock_guard lock(io.fd_mutex);
        fd = io.next_fd++;
        io.std_files.emplace(fd, std::move(file));
    }

    LOG_TRACE_IF(log_file_op, "{}: Opening file {} ({}), fd: {}", export_name, path, normalized_path, log_hex(fd));
    return fd;
}

int read_file(void *data, IOState &io, const SceUID fd, const SceSize size, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    assert(data != nullptr);
    assert(size >= 0);

    const auto file = find_file(io, fd);
    if (file) {
        std::lock_guard lock(file->mutex);
        if (file->closed)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const auto read = file->read(data, 1, size);
        LOG_TRACE_IF(log_file_op && log_file_read, "{}: Reading {} bytes of fd {}", export_name, read, log_hex(fd));
        if (read < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        return static_cast<int>(read);
    }

    TtyType tty_type = TTY_UNKNOWN;
    bool tty_found = false;
    {
        std::lock_guard lock(io.fd_mutex);
        const auto tty_file = io.tty_files.find(fd);
        if (tty_file != io.tty_files.end()) {
            tty_found = true;
            tty_type = tty_file->second;
        }
    }
    if (tty_found) {
        if (tty_type == TTY_IN) {
            std::cin.read(static_cast<char *>(data), size);
            LOG_TRACE_IF(log_file_op && log_file_read, "{}: Reading terminal fd: {}, size: {}", export_name, log_hex(fd), size);
            return size;
        }
        return IO_ERROR_UNK();
    }

    return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
}

int sync_file(IOState &io, const SceUID fd, const int flag, const char *export_name) {
    // Vita3K has no I/O scheduler or per-mount scheduler ioctl, so use the synchronous VFS backend path.
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const std::lock_guard lock(file->mutex);
    if (file->closed || !file->is_regular_file())
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!file->is_opened_for_writing())
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (file->sync(flag) != 0) {
        LOG_ERROR("{}: failed to synchronize fd {}", export_name, log_hex(fd));
        return IO_ERROR(SCE_ERROR_ERRNO_EIO);
    }

    LOG_TRACE_IF(log_file_op, "{}: Synchronizing fd {}", export_name, log_hex(fd));
    return 0;
}

bool read_file_to_buffer(IOState &io, const char *path, const fs::path &vita_fs_path, std::vector<uint8_t> &buffer, const char *export_name, size_t max_size, int *open_error, bool quiet_missing_mount) {
    buffer.clear();
    const auto fd = open_file(io, path, SCE_O_RDONLY, vita_fs_path, export_name, quiet_missing_mount);
    if (open_error)
        *open_error = fd < 0 ? fd : 0;
    if (fd < 0)
        return false;
    struct FileCloser {
        IOState &io;
        SceUID fd;
        const char *name;
        ~FileCloser() {
            if (close_file(io, fd, name) < 0)
                LOG_WARN("Failed to close file descriptor {}", fd);
        }
    } closer{ io, fd, export_name };
    const auto size = seek_file(fd, 0, SCE_SEEK_END, io, export_name);
    if (size < 0 || static_cast<uint64_t>(size) > buffer.max_size() || static_cast<uint64_t>(size) > max_size || seek_file(fd, 0, SCE_SEEK_SET, io, export_name) < 0) {
        LOG_ERROR("Cannot determine file size for fd {}", fd);
        return false;
    }
    buffer.resize(static_cast<size_t>(size));
    size_t offset = 0;
    while (offset < buffer.size()) {
        const auto count = static_cast<SceSize>(std::min<size_t>(buffer.size() - offset, 1024 * 1024));
        const auto read = read_file(buffer.data() + offset, io, fd, count, export_name);
        if (read <= 0) {
            LOG_ERROR("Cannot read complete file for fd {}", fd);
            buffer.clear();
            return false;
        }
        offset += static_cast<size_t>(read);
    }
    return true;
}

constexpr int ASYNC_BUSY = static_cast<int>(0x80010010u);
constexpr int ASYNC_READ_ERROR = static_cast<int>(0x80010005u);
constexpr uint32_t ASYNC_RESULT_SIZE = 24;
constexpr uint32_t GUEST_PAGE_SIZE = 4096;

struct GuestPin {
    MemState *mem;
    uint64_t id;

    GuestPin(MemState &state, uint64_t pin)
        : mem(&state)
        , id(pin) {}
    GuestPin(const GuestPin &) = delete;
    GuestPin &operator=(const GuestPin &) = delete;
    GuestPin(GuestPin &&other) noexcept
        : mem(other.mem)
        , id(other.id) { other.id = 0; }
    ~GuestPin() {
        if (id)
            unpin_guest_memory(*mem, id);
    }
};

static int copy_guest_file_path(MemState &mem, Ptr<const char> path, std::string &value, const char *export_name) {
    if (!path) {
        LOG_ERROR("{}: null guest file path", export_name);
        return SCE_ERROR_ERRNO_EINVAL;
    }
    constexpr uint32_t max_path_buffer_size = 1024;
    try {
        value.reserve(max_path_buffer_size);
        while (value.size() < max_path_buffer_size) {
            const uint64_t address = static_cast<uint64_t>(path.address()) + value.size();
            if (address > std::numeric_limits<Address>::max()) {
                LOG_ERROR("{}: guest file path wraps around the address space", export_name);
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            }
            const auto guest_address = static_cast<Address>(address);
            const auto count = static_cast<uint32_t>(std::min<size_t>(max_path_buffer_size - value.size(), GUEST_PAGE_SIZE - (guest_address % GUEST_PAGE_SIZE)));
            std::array<char, GUEST_PAGE_SIZE> bytes{};
            if (!read_guest_memory(mem, guest_address, bytes.data(), count)) {
                LOG_ERROR("{}: invalid guest file path at {}", export_name, log_hex(address));
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            }
            const auto *end = static_cast<const char *>(std::memchr(bytes.data(), 0, count));
            value.append(bytes.data(), end ? static_cast<size_t>(end - bytes.data()) : count);
            if (end)
                return 0;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: unable to copy guest file path", export_name);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    LOG_ERROR("{}: guest file path exceeds {} bytes", export_name, max_path_buffer_size - 1);
    return SCE_ERROR_ERRNO_EINVAL;
}

int sync_device_guest(IOState &io, MemState &mem, Ptr<const char> device, int flag, const char *export_name) {
    std::string device_path;
    const int copy_result = copy_guest_file_path(mem, device, device_path, export_name);
    if (copy_result < 0)
        return IO_ERROR(copy_result);

    const size_t colon = device_path.find(':');
    if (colon == 0 || colon == std::string::npos) {
        LOG_ERROR("{}: invalid device path '{}'", export_name, device_path);
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    device_path.resize(colon + 1);

    const std::lock_guard savedata_lock(io.savedata_mutex);
    std::vector<std::pair<SceUID, std::shared_ptr<FileStats>>> files;
    {
        const std::lock_guard fd_lock(io.fd_mutex);
        for (const auto &[fd, file] : io.std_files) {
            const std::string_view path(file->get_vita_loc());
            if (file->is_opened_for_writing() && path.compare(0, device_path.size(), device_path) == 0)
                files.emplace_back(fd, file);
        }
    }

    for (const auto &[fd, file] : files) {
        const std::lock_guard file_lock(file->mutex);
        if (file->closed || !file->is_regular_file())
            continue;
        if (file->sync(flag) != 0) {
            LOG_ERROR("{}: failed to synchronize fd {} on device '{}'", export_name, log_hex(fd), device_path);
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
    }

    return 0;
}

SceUID open_file_guest(IOState &io, MemState &mem, Ptr<const char> path, int flags, const fs::path &vita_fs_path, const char *export_name) {
    std::string value;
    const int result = copy_guest_file_path(mem, path, value, export_name);
    if (result < 0)
        return result;
    const auto colon = value.find(':');
    if (colon != std::string::npos && is_trophy_mount_name(std::string_view(value).substr(0, colon + 1)))
        LOG_DEBUG("Opening Trophy file '{}' with flags {}", value, log_hex(flags));
    if (io.title_id != "PCSB00115")
        LOG_INFO("Opening file: {}", value);
    return open_file(io, value.c_str(), flags, vita_fs_path, export_name);
}

static void copy_guest(MemState &mem, Address address, void *buffer, size_t size, bool to_guest) {
    auto *bytes = static_cast<uint8_t *>(buffer);
    while (size) {
        const size_t count = std::min(size, size_t(GUEST_PAGE_SIZE - (address % GUEST_PAGE_SIZE)));
        auto *guest = Ptr<uint8_t>(address).get(mem);
        if (to_guest)
            std::memcpy(guest, bytes, count);
        else
            std::memcpy(bytes, guest, count);
        address += static_cast<Address>(count);
        bytes += count;
        size -= count;
    }
}

int open_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, Ptr<const char> path,
    int flags, Ptr<uint8_t> result, const fs::path &vita_fs_path, const char *export_name) {
    const auto pid = kernel.get_thread_process_id(thread_id);
    if (!pid)
        return IO_ERROR(SCE_KERNEL_ERROR_ERROR);

    std::string path_value;
    const int path_error = copy_guest_file_path(mem, path, path_value, export_name);
    if (path_error < 0)
        return IO_ERROR(path_error);

    const std::lock_guard submit_lock(io.async_mutex);
    if (io.async_stopping)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const std::array ranges{ GuestMemoryRange{ result.address(), result ? ASYNC_RESULT_SIZE : 0 } };
    uint64_t pin_id;
    try {
        pin_id = pin_guest_memory(mem, ranges);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not pin async result memory", export_name);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (!pin_id)
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    GuestPin pin(mem, pin_id);

    uint32_t cookie = 0;
    if (result)
        copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), false);

    try {
        auto event = std::make_shared<SimpleEvent>(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid, false);
        auto request = std::make_shared<AsyncIoRequest>();
        const SceUID id = kernel.get_next_uid();
        request->event = event;
        request->cleanup = [&kernel, id, thread_id, pid = *pid] {
            kernel.objects.remove<SimpleEvent>(id, thread_id, pid);
        };
        kernel.objects.add(event, id);
        io.async_requests.emplace(id, request);
        try {
            request->worker = std::thread([&io, &mem, request_ptr = request.get(), event, result, cookie,
                                              path = std::move(path_value), flags, vita_fs_path, export_name, pin = std::move(pin)]() mutable {
                int64_t open_result;
                try {
                    open_result = open_file(io, path.c_str(), flags, vita_fs_path, export_name);
                } catch (const std::bad_alloc &) {
                    LOG_ERROR("{}: cannot allocate while opening '{}'", export_name, path);
                    open_result = SCE_KERNEL_ERROR_NO_MEMORY;
                }
                if (result) {
                    uint32_t completion_status = 0;
                    copy_guest(mem, result.address(), &open_result, sizeof(open_result), true);
                    copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), true);
                    copy_guest(mem, result.address() + 20, &completion_status, sizeof(completion_status), true);
                }

                const std::lock_guard done_lock(io.async_mutex);
                request_ptr->finished = true;
                const SceUInt64 user_data = result ? result.address() : static_cast<SceUInt64>(open_result);
                const int error = event->set_system_event(1, user_data);
                if (error)
                    LOG_ERROR("{}: failed to signal request {}: {}", export_name, event->uid, log_hex(error));
            });
        } catch (const std::system_error &) {
            io.async_requests.erase(id);
            throw;
        } catch (const std::bad_alloc &) {
            io.async_requests.erase(id);
            throw;
        }
        return id;
    } catch (const std::system_error &error) {
        LOG_ERROR("{}: could not start worker: {}", export_name, error.what());
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not allocate async request", export_name);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

struct AsyncFileLease {
    std::shared_ptr<FileStats> file;

    explicit AsyncFileLease(std::shared_ptr<FileStats> opened)
        : file(std::move(opened)) {
        if (file) {
            bool closed;
            {
                std::lock_guard lock(file->mutex);
                closed = file->closed;
                if (!closed)
                    ++file->pending_async_io;
            }
            if (closed)
                file.reset();
        }
    }
    AsyncFileLease(const AsyncFileLease &) = delete;
    AsyncFileLease &operator=(const AsyncFileLease &) = delete;
    AsyncFileLease(AsyncFileLease &&) = default;
    ~AsyncFileLease() {
        if (!file)
            return;
        std::lock_guard lock(file->mutex);
        if (--file->pending_async_io == 0 && file->closed && file->close() != 0)
            LOG_ERROR("Failed to close file after asynchronous I/O: host errno {}", errno);
    }
};

int read_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<uint8_t> data, SceSize size, const char *export_name) {
    if (size > std::numeric_limits<int32_t>::max())
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    try {
        const std::array ranges{ GuestMemoryRange{ data.address(), size } };
        const uint64_t pin_id = pin_guest_memory(mem, ranges);
        if (!pin_id)
            return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const GuestPin pin(mem, pin_id);
        std::vector<uint8_t> buffer(std::max<SceSize>(size, 1));
        const int result = read_file(buffer.data(), io, fd, size, export_name);
        if (result > 0)
            copy_guest(mem, data.address(), buffer.data(), result, true);
        return result;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceIoReadAsync: could not pin guest memory");
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

int write_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const uint8_t> data, SceSize size, const char *export_name) {
    if (size > std::numeric_limits<int32_t>::max())
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    try {
        const std::array ranges{ GuestMemoryRange{ data.address(), size } };
        const uint64_t pin_id = pin_guest_memory(mem, ranges);
        if (!pin_id)
            return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const GuestPin pin(mem, pin_id);
        std::vector<uint8_t> buffer(std::max<SceSize>(size, 1));
        if (size)
            copy_guest(mem, data.address(), buffer.data(), size, false);
        return write_file(fd, buffer.data(), size, io, export_name);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceIoReadAsync: could not pin guest memory");
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

static int positioned_file_guest(IOState &io, MemState &mem, SceUID fd, Address data, SceSize size, SceOff offset, bool write, const char *export_name) {
    if (size > std::numeric_limits<int32_t>::max())
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    try {
        const std::array ranges{ GuestMemoryRange{ data, size } };
        const uint64_t pin_id = pin_guest_memory(mem, ranges);
        if (!pin_id)
            return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const GuestPin pin(mem, pin_id);
        std::vector<uint8_t> buffer(std::max<SceSize>(size, 1));
        if (write && size)
            copy_guest(mem, data, buffer.data(), size, false);
        const std::lock_guard savedata_lock(io.savedata_mutex);
        const auto file = find_file(io, fd);
        if (!file)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const std::lock_guard lock(file->mutex);
        if (file->closed || (write && !file->can_write_file()))
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const SceOff original = file->tell();
        if (original < 0 || !file->seek(offset, SCE_SEEK_SET))
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const SceOff result = write ? file->write(buffer.data(), 1, size) : file->read(buffer.data(), 1, size);
        if (!file->seek(original, SCE_SEEK_SET)) {
            LOG_ERROR("{}: failed to restore position of fd {}", export_name, log_hex(fd));
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        if (result < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        if (!write && result)
            copy_guest(mem, data, buffer.data(), static_cast<size_t>(result), true);
        return static_cast<int>(result);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate or pin a {}-byte positioned IO buffer", export_name, size);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

int pread_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<uint8_t> data, SceSize size, SceOff offset, const char *export_name) {
    return positioned_file_guest(io, mem, fd, data.address(), size, offset, false, export_name);
}

int pwrite_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const uint8_t> data, SceSize size, SceOff offset, const char *export_name) {
    return positioned_file_guest(io, mem, fd, data.address(), size, offset, true, export_name);
}

int complete_async_io(IOState &io, SceUID request_id, const char *export_name) {
    std::shared_ptr<AsyncIoRequest> request;
    {
        const std::lock_guard lock(io.async_mutex);
        const auto it = io.async_requests.find(request_id);
        if (it == io.async_requests.end())
            return IO_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
        SceUInt32 pattern = 0;
        const int error = it->second->event->get_pattern(pattern);
        if (error)
            return IO_ERROR(error);
        // A pending operation cannot be destroyed safely by the emulator.
        if (!it->second->finished || pattern != 0)
            return IO_ERROR(ASYNC_BUSY);
        request = std::move(it->second);
        io.async_requests.erase(it);
    }
    request.reset();
    return 0;
}

static std::string standardize_path(std::string_view path) {
    if (!path.starts_with("app0:"))
        return std::string(path);

    std::string result = "app0:/";
    size_t position = path.size() > 5 && path[5] == '/' ? 6 : 5;
    while (position < path.size()) {
        const auto separator = path.find('/', position);
        const auto component = path.substr(position, separator == std::string_view::npos ? separator : separator - position);
        if (!component.empty() && component != ".") {
            result.append(component);
            if (separator != std::string_view::npos)
                result.push_back('/');
        }
        if (separator == std::string_view::npos)
            break;
        position = separator + 1;
    }
    return result;
}

SceUID create_overlay(IOState &io, SceFiosProcessOverlay *fios_overlay) {
    std::lock_guard<std::mutex> lock(io.overlay_mutex);

    FiosOverlay overlay{
        .id = io.next_overlay_id++,
        .type = fios_overlay->type,
        .order = fios_overlay->order,
        .process_id = fios_overlay->process_id,
        .dst = standardize_path(fios_overlay->dst),
        .src = standardize_path(fios_overlay->src)
    };

    // lower order first and in case of equality, last one inserted first
    size_t overlay_index = 0;
    while (overlay_index < io.overlays.size() && io.overlays[overlay_index].order < overlay.order)
        overlay_index++;
    auto res = overlay.id;
    io.overlays.insert(io.overlays.begin() + overlay_index, std::move(overlay));
    return res;
}

std::vector<std::string> resolve_overlay_paths(IOState &io, const char *input, const fs::path &vita_fs_path, const bool for_write, const SceUInt32 min_order, const SceUInt32 max_order, const bool for_directory, const bool apply_overlays) {
    const auto resolve_mount = [&](std::string path) {
        const auto colon = path.find(':');
        if (colon == std::string::npos)
            return path;
        std::lock_guard lock(io.appmeta_mutex);
        return resolve_mount_alias(io, path.substr(0, colon + 1)) + path.substr(colon + 1);
    };
    if (is_appmeta_path(input))
        return { resolve_mount(input) };
    {
        std::lock_guard lock(io.appmeta_mutex);
        const std::string_view path(input);
        const auto savedata_mount = io.virtual_pfs_mounts.find({ vfs::MountType::SaveData, "savedata0:" });
        if (savedata_mount != io.virtual_pfs_mounts.end() && path.starts_with("savedata0:"))
            return { savedata_mount->second + std::string(path.substr(10)) };
        if (savedata_mount != io.virtual_pfs_mounts.end() && path.starts_with("savedata1:"))
            return { "PD000000000000d0:" };
    }
    const std::string addcont_input(input);
    if (addcont_input.starts_with("addcont0:")) {
        auto relative = addcont_input.substr(9);
        while (!relative.empty() && relative.front() == '/')
            relative.erase(0, 1);
        if (relative.find_first_of("\\:") != std::string::npos)
            return { "PD000000000000d0:" };
        for (const auto &component : fs::path(relative)) {
            if (component == "." || component == "..")
                return { "PD000000000000d0:" };
        }
        const auto slash = relative.find('/');
        const auto entitlement = relative.substr(0, slash);
        if (!entitlement.empty()) {
            {
                std::lock_guard lock(io.appmeta_mutex);
                const auto mount = io.virtual_pfs_mounts.find({ vfs::MountType::AddCont, entitlement });
                if (mount != io.virtual_pfs_mounts.end())
                    return { mount->second + (slash == std::string::npos ? "" : relative.substr(slash)) };
            }
            if (slash != std::string::npos) {
                bool protected_addcont = false;
                if (!pfsmgr::has_databases(vita_fs_path / "ux0" / "addcont" / io.addcont / entitlement, protected_addcont) || protected_addcont)
                    return { "PD000000000000d0:" };
            }
        }
    }
    std::lock_guard<std::mutex> lock(io.overlay_mutex);

    const auto modification_time = [&](const std::string &path) -> std::optional<std::chrono::seconds> {
        const auto host_path = find_host_path(io, expand_unresolved_path(io, path.c_str(), vita_fs_path));
        if (host_path.empty())
            return std::nullopt;
        std::error_code ec;
        const auto time = fs::last_write_time(host_path, ec);
        if (ec) {
            if (ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
                LOG_WARN("Cannot stat overlay path '{}': {}", host_path, ec.message());
            return std::nullopt;
        }
        return std::chrono::floor<std::chrono::seconds>(time.time_since_epoch());
    };

    const bool application_path = standardize_path(input).starts_with("app0:");
    const auto resolve_from = [&](auto &&self, std::string curr_path, size_t overlay_idx) -> std::vector<std::string> {
        while (apply_overlays && overlay_idx < io.overlays.size()) {
            if (is_appmeta_path(curr_path))
                break;
            const FiosOverlay &overlay = io.overlays[overlay_idx++];
            if (overlay.order < min_order)
                continue;
            if (overlay.order > max_order)
                break;
            if (!curr_path.starts_with(overlay.dst)
                || (curr_path.size() > overlay.dst.size() && !overlay.dst.ends_with('/') && curr_path[overlay.dst.size()] != '/'))
                continue;

            const auto candidate = overlay.src + curr_path.substr(overlay.dst.size());
            if (overlay.type == SCE_FIOS_OVERLAY_TYPE_OPAQUE || (overlay.type == SCE_FIOS_OVERLAY_TYPE_WRITABLE && for_write && !for_directory)) {
                curr_path = candidate;
            } else {
                auto candidates = self(self, candidate, overlay_idx);
                auto fallback = self(self, curr_path, overlay_idx);
                if (!for_write && overlay.type == SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT) {
                    for (const auto &path : candidates) {
                        const auto host_path = find_host_path(io, expand_unresolved_path(io, path.c_str(), vita_fs_path));
                        if (fs::exists(host_path))
                            continue;
                        auto parent = host_path.parent_path();
                        while (!parent.empty() && parent != parent.root_path()) {
                            if (fs::is_regular_file(find_host_path(io, parent)))
                                return std::vector<std::string>{ path };
                            parent = parent.parent_path();
                        }
                    }
                }
                std::erase_if(candidates, [&](const std::string &path) {
                    return !fs::exists(find_host_path(io, expand_unresolved_path(io, path.c_str(), vita_fs_path)))
                        && !game_data_path_is_tracked(io, path);
                });
                if (overlay.type == SCE_FIOS_OVERLAY_TYPE_NEWER && !for_directory && !candidates.empty()) {
                    const auto candidate_time = modification_time(candidates.front());
                    const auto fallback_time = modification_time(fallback.front());
                    if (!candidate_time || (fallback_time && *fallback_time >= *candidate_time))
                        return fallback;
                }
                candidates.insert(candidates.end(), fallback.begin(), fallback.end());
                return candidates;
            }
        }
        const auto game_base = io.virtual_pfs_mounts.find(vfs::application_game_data_base_key);
        const auto game_patch = io.virtual_pfs_mounts.find(vfs::application_game_data_patch_key);
        if (application_path && game_base != io.virtual_pfs_mounts.end()) {
            if (curr_path.starts_with("app0:"))
                curr_path = game_base->second + curr_path.substr(5);
            else if (game_patch != io.virtual_pfs_mounts.end()) {
                const auto patch_prefix = "ux0:/patch/" + io.title_id + "/";
                if (curr_path.starts_with(patch_prefix))
                    curr_path = game_patch->second + "/" + curr_path.substr(patch_prefix.size());
            }
        }
        return { resolve_mount(std::move(curr_path)) };
    };

    return resolve_from(resolve_from, standardize_path(input), 0);
}

std::vector<std::string> resolve_overlay_paths(IOState &io, const char *input, const fs::path &vita_fs_path, const bool for_write, const SceUInt32 min_order, const SceUInt32 max_order, const bool for_directory) {
    return resolve_overlay_paths(io, input, vita_fs_path, for_write, min_order, max_order, for_directory, true);
}

std::string resolve_path(IOState &io, const char *input, const fs::path &vita_fs_path, const bool for_write, const SceUInt32 min_order, const SceUInt32 max_order, const bool apply_overlays) {
    return resolve_overlay_paths(io, input, vita_fs_path, for_write, min_order, max_order, false, apply_overlays).front();
}

std::string resolve_path(IOState &io, const char *input, const fs::path &vita_fs_path, const bool for_write, const SceUInt32 min_order, const SceUInt32 max_order) {
    return resolve_path(io, input, vita_fs_path, for_write, min_order, max_order, true);
}

int resolve_overlay_path_guest(IOState &io, MemState &mem, Ptr<const char> input, Ptr<char> output, SceUInt32 output_size, int mode, SceUInt32 min_order, SceUInt32 max_order, const fs::path &vita_fs_path, const char *export_name, const bool apply_overlays) {
    if (mode != 0 && mode != 1)
        return static_cast<int>(0x80820020u);
    std::string path;
    const int error = copy_guest_file_path(mem, input, path, export_name);
    if (error < 0)
        return error;
    const std::string resolved = resolve_path(io, path.c_str(), vita_fs_path, mode == 1, min_order, max_order, apply_overlays);
    if (resolved.size() >= output_size)
        return static_cast<int>(0x80820018u);
    if (!output || !write_guest_memory_padded(mem, output.address(), resolved.c_str(), static_cast<uint32_t>(resolved.size() + 1), output_size)) {
        LOG_ERROR("{}: invalid guest overlay output", export_name);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return 0;
}

int resolve_overlay_path_guest(IOState &io, MemState &mem, Ptr<const char> input, Ptr<char> output, SceUInt32 output_size, int mode, SceUInt32 min_order, SceUInt32 max_order, const fs::path &vita_fs_path, const char *export_name) {
    return resolve_overlay_path_guest(io, mem, input, output, output_size, mode, min_order, max_order, vita_fs_path, export_name, true);
}

int read_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, SceUID fd,
    Ptr<uint8_t> data, SceSize size, Ptr<uint8_t> result, const char *export_name) {
    const auto pid = kernel.get_thread_process_id(thread_id);
    if (!pid)
        return IO_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard submit_lock(io.async_mutex);
    if (io.async_stopping)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (size > std::numeric_limits<int32_t>::max())
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);
    AsyncFileLease lease(find_file(io, fd));
    if (!lease.file || !(lease.file->get_open_mode() & SCE_O_RDONLY))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const std::array ranges{ GuestMemoryRange{ data.address(), size },
        GuestMemoryRange{ result.address(), result ? ASYNC_RESULT_SIZE : 0 } };
    uint64_t pin_id;
    try {
        pin_id = pin_guest_memory(mem, ranges);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceIoReadAsync: could not pin guest memory");
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (!pin_id)
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    GuestPin pin(mem, pin_id);
    uint32_t cookie = 0;
    if (result)
        copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), false);

    try {
        auto event = std::make_shared<SimpleEvent>(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid, false);
        auto request = std::make_shared<AsyncIoRequest>();
        const SceUID id = kernel.get_next_uid();
        request->event = event;
        request->cleanup = [&kernel, id, thread_id, pid = *pid] {
            kernel.objects.remove<SimpleEvent>(id, thread_id, pid);
        };
        kernel.objects.add(event, id);
        io.async_requests.emplace(id, request);
        try {
            request->worker = std::thread([&io, &mem, request_ptr = request.get(), lease = std::move(lease),
                                              event, data, size, result, cookie, pin = std::move(pin)]() mutable {
                int64_t read_result;
                try {
                    std::vector<uint8_t> buffer(std::min<size_t>(size, 1024 * 1024));
                    size_t total = 0;
                    bool read_failed = false;
                    const std::lock_guard savedata_lock(io.savedata_mutex);
                    const std::lock_guard state_lock(lease.file->mutex);
                    const auto file_lock = lease.file->lock_operations();
                    while (!read_failed && total < size) {
                        const size_t requested = std::min(buffer.size(), size_t(size) - total);
                        const auto read = lease.file->read_unlocked(buffer.data(), requested);
                        if (read < 0) {
                            read_failed = true;
                            break;
                        }
                        const auto count = static_cast<size_t>(read);
                        if (count)
                            copy_guest(mem, data.address() + static_cast<Address>(total), buffer.data(), count, true);
                        total += count;
                        if (count < requested)
                            break;
                    }
                    if (!read_failed && (total == size || total != 0 || !lease.file->has_read_error_unlocked()))
                        read_result = static_cast<int64_t>(total);
                    else
                        read_result = ASYNC_READ_ERROR;
                } catch (const std::bad_alloc &) {
                    LOG_ERROR("sceIoReadAsync: cannot allocate {} bytes", size);
                    read_result = static_cast<int>(SCE_KERNEL_ERROR_NO_MEMORY);
                }
                if (result) {
                    uint32_t zero = 0;
                    copy_guest(mem, result.address(), &read_result, sizeof(read_result), true);
                    copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), true);
                    copy_guest(mem, result.address() + 20, &zero, sizeof(zero), true);
                }
                const std::lock_guard done_lock(io.async_mutex);
                request_ptr->finished = true;
                const SceUInt64 user_data = result ? result.address() : static_cast<SceUInt64>(read_result);
                const int error = event->set_system_event(1, user_data);
                if (error)
                    LOG_ERROR("sceIoReadAsync: failed to signal request {}: {}", event->uid, log_hex(error));
            });
        } catch (const std::system_error &) {
            io.async_requests.erase(id);
            throw;
        } catch (const std::bad_alloc &) {
            io.async_requests.erase(id);
            throw;
        }
        return id;
    } catch (const std::system_error &error) {
        LOG_ERROR("sceIoReadAsync: could not start worker: {}", error.what());
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceIoReadAsync: could not allocate request");
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

int write_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, SceUID fd,
    Ptr<const uint8_t> data, SceSize size, Ptr<uint8_t> result, const char *export_name) {
    const auto pid = kernel.get_thread_process_id(thread_id);
    if (!pid)
        return IO_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard submit_lock(io.async_mutex);
    if (io.async_stopping)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (size > std::numeric_limits<int32_t>::max())
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);

    AsyncFileLease lease(find_file(io, fd));
    bool is_tty = false;
    {
        const std::lock_guard fd_lock(io.fd_mutex);
        is_tty = io.tty_files.contains(fd);
    }
    if ((!lease.file && !is_tty) || (lease.file && !lease.file->can_write_file()))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const std::array ranges{ GuestMemoryRange{ data.address(), size },
        GuestMemoryRange{ result.address(), result ? ASYNC_RESULT_SIZE : 0 } };
    uint64_t pin_id;
    try {
        pin_id = pin_guest_memory(mem, ranges);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not pin guest memory", export_name);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (!pin_id)
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    GuestPin pin(mem, pin_id);

    std::vector<uint8_t> buffer;
    try {
        buffer.resize(std::max<SceSize>(size, 1));
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate {} bytes", export_name, size);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (size)
        copy_guest(mem, data.address(), buffer.data(), size, false);

    uint32_t cookie = 0;
    if (result)
        copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), false);

    try {
        auto event = std::make_shared<SimpleEvent>(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid, false);
        auto request = std::make_shared<AsyncIoRequest>();
        const SceUID id = kernel.get_next_uid();
        request->event = event;
        request->cleanup = [&kernel, id, thread_id, pid = *pid] {
            kernel.objects.remove<SimpleEvent>(id, thread_id, pid);
        };
        kernel.objects.add(event, id);
        io.async_requests.emplace(id, request);
        try {
            request->worker = std::thread([&io, &mem, request_ptr = request.get(), event, fd, size, result, cookie,
                                              buffer = std::move(buffer), export_name, lease = std::move(lease), pin = std::move(pin)]() mutable {
                int64_t write_result;
                try {
                    write_result = write_file(fd, buffer.data(), size, io, export_name);
                } catch (const std::bad_alloc &) {
                    LOG_ERROR("{}: cannot allocate while writing fd {}", export_name, log_hex(fd));
                    write_result = SCE_KERNEL_ERROR_NO_MEMORY;
                }
                if (result) {
                    uint32_t completion_status = 0;
                    copy_guest(mem, result.address(), &write_result, sizeof(write_result), true);
                    copy_guest(mem, result.address() + 8, &cookie, sizeof(cookie), true);
                    copy_guest(mem, result.address() + 20, &completion_status, sizeof(completion_status), true);
                }

                const std::lock_guard done_lock(io.async_mutex);
                request_ptr->finished = true;
                const SceUInt64 user_data = result ? result.address() : static_cast<SceUInt64>(write_result);
                const int error = event->set_system_event(1, user_data);
                if (error)
                    LOG_ERROR("{}: failed to signal request {}: {}", export_name, event->uid, log_hex(error));
            });
        } catch (const std::system_error &) {
            io.async_requests.erase(id);
            throw;
        } catch (const std::bad_alloc &) {
            io.async_requests.erase(id);
            throw;
        }
        return id;
    } catch (const std::system_error &error) {
        LOG_ERROR("{}: could not start worker: {}", export_name, error.what());
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not allocate async request", export_name);
        return IO_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
}

int write_file(SceUID fd, const void *data, const SceSize size, IOState &io, const char *export_name) {
    assert(data != nullptr);
    assert(size >= 0);

    if (fd < 0) {
        LOG_WARN("Error writing fd: {}, size: {}", log_hex(fd), size);
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }

    TtyType tty_type = TTY_UNKNOWN;
    bool tty_found = false;
    {
        std::lock_guard lock(io.fd_mutex);
        const auto tty_file = io.tty_files.find(fd);
        if (tty_file != io.tty_files.end()) {
            tty_found = true;
            tty_type = tty_file->second;
        }
    }
    if (tty_found) {
        if (tty_type & TTY_OUT) {
            std::string s(static_cast<char const *>(data), size);

            // trim newline
            if (io.redirect_stdio) {
                std::cout << s;
            } else {
                if (!s.empty() && s.back() == '\n')
                    s.pop_back();
                LOG_TRACE_IF(log_file_op, "*** TTY: {}", s);
            }

            return size;
        }
        return IO_ERROR_UNK();
    }

    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!fs::is_directory(file->get_system_location().parent_path())) {
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT); // TODO: Is it the right error code?
    }

    if (file->is_protected_savedata_file()) {
        const std::lock_guard savedata_lock(io.savedata_mutex);
        std::lock_guard lock(file->mutex);
        if (file->closed || !file->can_write_file())
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        if (size == 0)
            return 0;
        const auto offset = file->tell();
        if (offset < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        uint64_t end_offset = 0;
        const int written = write_protected_savedata_file(io, file->get_savedata_access(), file->get_savedata_relative_path(),
            static_cast<uint64_t>(offset), std::span(static_cast<const uint8_t *>(data), static_cast<size_t>(size)),
            file->appends_writes(), end_offset);
        if (written < 0)
            return written;
        if (!file->seek(static_cast<SceOff>(end_offset), SCE_SEEK_SET))
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        LOG_TRACE_IF(log_file_op, "{}: Writing to protected savedata fd: {}, size: {}", export_name, log_hex(fd), size);
        return written;
    }

    if (file->can_write_file()) {
        std::lock_guard lock(file->mutex);
        if (file->closed)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const auto written = file->write(data, 1, size);
        LOG_TRACE_IF(log_file_op, "{}: Writing to fd: {}, size: {}", export_name, log_hex(fd), size);
        return static_cast<int>(written);
    }

    return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
}

int truncate_file(const SceUID fd, unsigned long long length, IOState &io, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (file->is_protected_savedata_file()) {
        const std::lock_guard savedata_lock(io.savedata_mutex);
        std::lock_guard lock(file->mutex);
        if (file->closed || !file->can_write_file())
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        const int result = truncate_protected_savedata_file(io, file->get_savedata_access(), file->get_savedata_relative_path(), length);
        LOG_TRACE_IF(log_file_op, "{}: Truncating protected savedata fd: {}, to size: {}", export_name, log_hex(fd), length);
        return result;
    }
    std::lock_guard lock(file->mutex);
    if (file->closed || !file->can_write_file())
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto trunc = file->truncate(length);
    LOG_TRACE_IF(log_file_op, "{}: Truncating fd: {}, to size: {}", export_name, log_hex(fd), length);
    return trunc;
}

SceOff seek_file(const SceUID fd, const SceOff offset, const SceIoSeekMode whence, IOState &io, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    if (!(whence == SCE_SEEK_SET || whence == SCE_SEEK_CUR || whence == SCE_SEEK_END))
        return IO_ERROR(SCE_ERROR_ERRNO_EOPNOTSUPP);

    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!file->seek(offset, whence))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    const auto log_mode = [](const SceIoSeekMode whence) -> const char * {
        switch (whence) {
            STR_CASE(SCE_SEEK_SET);
            STR_CASE(SCE_SEEK_CUR);
            STR_CASE(SCE_SEEK_END);
        default:
            return "INVALID";
        }
    };

    LOG_TRACE_IF(log_file_op && log_file_seek, "{}: Seeking fd: {}, offset: {}, whence: {}", export_name, log_hex(fd), log_hex(offset), log_mode(whence));
    return file->tell();
}

SceOff tell_file(IOState &io, const SceUID fd, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);

    const auto std_file = find_file(io, fd);

    if (!std_file) {
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }

    std::lock_guard lock(std_file->mutex);
    if (std_file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    return std_file->tell();
}

int stat_file(IOState &io, const char *file, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name, const SceUID fd) {
    const std::string relative_path = resolve_trophy_relative_path(io, file);
    file = relative_path.c_str();
    const std::lock_guard savedata_lock(io.savedata_mutex);
    assert(statp != nullptr);

    memset(statp, '\0', sizeof(SceIoStat));

    fs::path file_path = "";
    std::string mounted_path;
    if (fd == invalid_fd) {
        if (is_appmeta_path(file)) {
            file_path = appmeta_host_path(io, file);
            if (file_path.empty())
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            mounted_path = file;
        } else {
            auto device = device::get_device(file);
            auto device_for_icase = device;
            if (device == VitaIoDevice::_INVALID) {
                LOG_ERROR("Cannot find device for path: {}", file);
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            }

            const auto resolved_path = resolve_path(io, file, vita_fs_path);
            if (is_appmeta_path(resolved_path))
                return stat_file(io, resolved_path.c_str(), statp, vita_fs_path, export_name);
            device = device::get_device(resolved_path);
            const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
            if ((device == VitaIoDevice::savedata0 || device == VitaIoDevice::savedata1) && io.device_paths.savedata0.empty()) {
                LOG_ERROR("Cannot translate path: {}", file);
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            }
            file_path = find_host_path(io, device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio));

            if (!fs::exists(file_path)) {
                if (io.case_isens_find_enabled) {
                    // Attempt a case-insensitive file search.
                    const auto original_file_path = file_path;
                    const auto cached_path = find_in_cache(io, string_utils::tolower(file_path.string()));
                    if (!cached_path.empty()) {
                        file_path = cached_path;
                        LOG_TRACE("Found cached filepath at {}", file_path);
                    } else {
                        const bool path_found = find_case_isens_path(io, device_for_icase, translated_path, file_path);
                        file_path = find_in_cache(io, string_utils::tolower(file_path.string()));
                        if (!file_path.empty() && path_found) {
                            LOG_TRACE("Found file on case-sensitive filesystem at {}", file_path);
                        } else {
                            LOG_ERROR("Missing file at {} (target path: {})", original_file_path, file);
                            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                        }
                    }
                } else {
                    LOG_ERROR("Missing file at {} (target path: {})", file_path, file);
                    return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                }
            }
            LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting file: {} ({})", export_name, file, device::construct_normalized_path(device, translated_path));
        }
    } else { // We have previously opened and defined the location
        const auto fd_file = find_file(io, fd);
        if (!fd_file)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

        std::lock_guard lock(fd_file->mutex);
        if (fd_file->closed)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        if (is_appmeta_path(fd_file->get_vita_loc())) {
            file_path = appmeta_host_path(io, fd_file->get_vita_loc());
            if (file_path.empty())
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            mounted_path = fd_file->get_vita_loc();
        } else {
            file_path = fd_file->get_system_location();
        }
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting fd: {}", export_name, log_hex(fd));

        statp->st_attr = fd_file->get_file_mode();
    }

    std::uint64_t last_access_time_ticks;
    std::uint64_t creation_time_ticks;
    std::uint64_t last_modification_time_ticks;

#ifdef _WIN32
    struct _stati64 sb;
    if (_wstati64(file_path.generic_wstring().c_str(), &sb) < 0)
        return IO_ERROR_UNK();
#else
    struct stat64 sb;
    if (stat64(file_path.generic_string().c_str(), &sb) < 0)
        return IO_ERROR_UNK();
#endif

    last_access_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_atime) * VITA_CLOCKS_PER_SEC;
    creation_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_ctime) * VITA_CLOCKS_PER_SEC;
    last_modification_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_mtime) * VITA_CLOCKS_PER_SEC;

#ifndef _WIN32
#undef st_atime
#undef st_mtime
#undef st_ctime
#endif

    // report regular files as readable but not executable
    statp->st_mode = SCE_S_IRUSR | SCE_S_IRGRP | SCE_S_IROTH;

    if (fs::is_regular_file(file_path)) {
        statp->st_size = fs::file_size(file_path);
        if (!mounted_path.empty()) {
            const auto resolved_layer = game_data_layer(io, mounted_path.c_str(), file_path);
            if (!resolved_layer)
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            if (resolved_layer->layer) {
                try {
                    const auto *entry = resolved_layer->layer->find(resolved_layer->relative);
                    if (!entry)
                        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                    statp->st_size = entry->size;
                } catch (const std::runtime_error &error) {
                    LOG_ERROR("Cannot stat PFS file '{}': {}", mounted_path, error.what());
                    return IO_ERROR(SCE_ERROR_ERRNO_EIO);
                }
            }
        }
        statp->st_attr = SCE_SO_IFREG;
        statp->st_mode |= SCE_S_IFREG;
    }
    if (fs::is_directory(file_path)) {
        statp->st_attr = SCE_SO_IFDIR;
        statp->st_mode |= SCE_S_IFDIR | SCE_S_IXUSR | SCE_S_IXGRP | SCE_S_IXOTH;
    }

    __RtcTicksToPspTime(&statp->st_atime, last_access_time_ticks);
    __RtcTicksToPspTime(&statp->st_mtime, last_modification_time_ticks);
    __RtcTicksToPspTime(&statp->st_ctime, creation_time_ticks);

    return 0;
}

int stat_file_by_fd(IOState &io, const SceUID fd, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name) {
    assert(statp != nullptr);
    memset(statp, '\0', sizeof(SceIoStat));

    if (fd == invalid_fd)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    return stat_file(io, nullptr, statp, vita_fs_path, export_name, fd);
}

template <typename Stat>
static int write_guest_stat(MemState &mem, Ptr<SceIoStat> statp, const char *export_name, Stat stat) {
    const std::array ranges{ GuestMemoryRange{ statp.address(), sizeof(SceIoStat) } };
    const uint64_t pin_id = pin_guest_memory(mem, ranges);
    if (!statp || !pin_id) {
        if (pin_id)
            unpin_guest_memory(mem, pin_id);
        LOG_ERROR("{}: invalid guest stat output at {}", export_name, log_hex(statp.address()));
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    const GuestPin pin(mem, pin_id);
    SceIoStat result{};
    const int error = stat(result);
    copy_guest(mem, statp.address(), &result, sizeof(result), true);
    return error;
}

int stat_file_guest(IOState &io, MemState &mem, Ptr<const char> path, Ptr<SceIoStat> statp, const fs::path &vita_fs_path, const char *export_name) {
    std::string value;
    const int error = copy_guest_file_path(mem, path, value, export_name);
    if (error < 0)
        return error;
    const int result = write_guest_stat(mem, statp, export_name, [&](SceIoStat &result) {
        return stat_file(io, value.c_str(), &result, vita_fs_path, export_name);
    });
    if (result < 0 && result != SCE_ERROR_ERRNO_ENOENT)
        LOG_WARN("{}: sceIoGetstat('{}') returned {}", export_name, value, log_hex(result));
    return result;
}

int stat_file_by_fd_guest(IOState &io, MemState &mem, SceUID fd, Ptr<SceIoStat> statp, const fs::path &vita_fs_path, const char *export_name) {
    return write_guest_stat(mem, statp, export_name, [&](SceIoStat &result) {
        return stat_file_by_fd(io, fd, &result, vita_fs_path, export_name);
    });
}

template <typename Operation>
static int with_guest_io_path(MemState &mem, Ptr<const char> path, const char *export_name, Operation operation) {
    std::string value;
    const int error = copy_guest_file_path(mem, path, value, export_name);
    return error < 0 ? error : operation(value.c_str());
}

int remove_file_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, path, export_name, [&](const char *name) { return remove_file(io, name, vita_fs_path, export_name); });
}

int rename_guest(IOState &io, MemState &mem, Ptr<const char> old_path, Ptr<const char> new_path, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, old_path, export_name, [&](const char *old_name) {
        return with_guest_io_path(mem, new_path, export_name, [&](const char *new_name) {
            return rename(io, old_name, new_name, vita_fs_path, export_name);
        });
    });
}

SceUID open_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, path, export_name, [&](const char *name) { return open_dir(io, name, vita_fs_path, export_name); });
}

SceUID read_dir_guest(IOState &io, MemState &mem, SceUID fd, Ptr<SceIoDirent> dent, const fs::path &vita_fs_path, const char *export_name) {
    const std::array ranges{ GuestMemoryRange{ dent.address(), sizeof(SceIoDirent) } };
    const uint64_t pin_id = pin_guest_memory(mem, ranges);
    if (!pin_id) {
        LOG_ERROR("{}: invalid guest directory output at {}", export_name, log_hex(dent.address()));
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const GuestPin pin(mem, pin_id);
    SceIoDirent result{};
    copy_guest(mem, dent.address(), &result, sizeof(result), false);
    const int error = read_dir(io, fd, &result, vita_fs_path, export_name);
    copy_guest(mem, dent.address(), &result, sizeof(result), true);
    return error;
}

int create_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, int mode, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, path, export_name, [&](const char *name) { return create_dir(io, name, mode, vita_fs_path, export_name); });
}

int remove_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, path, export_name, [&](const char *name) { return remove_dir(io, name, vita_fs_path, export_name); });
}

int close_file(IOState &io, const SceUID fd, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);

    LOG_TRACE_IF(log_file_op, "{}: Closing file fd: {}", export_name, log_hex(fd));

    StdFiles::node_type file;
    {
        std::lock_guard lock(io.fd_mutex);
        io.tty_files.erase(fd);
        file = io.std_files.extract(fd);
    }

    if (!file.empty()) {
        const auto &opened_file = file.mapped();
        std::lock_guard lock(opened_file->mutex);
        opened_file->closed = true;
        if (opened_file->pending_async_io == 0 && opened_file->close() != 0) {
            LOG_ERROR("Failed to close file fd {}: host errno {}", log_hex(fd), errno);
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
    }

    return 0;
}

int remove_file(IOState &io, const char *file, const fs::path &vita_fs_path, const char *export_name) {
    const std::string relative_path = resolve_trophy_relative_path(io, file);
    file = relative_path.c_str();
    if (std::string_view(file).starts_with("trophy_sys0:")) {
        const auto host_path = appmeta_host_path(io, file);
        if (host_path.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

        const auto mounted_file = game_data_layer(io, file, host_path);
        if (!mounted_file || mounted_file->layer)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

        std::error_code error_code{};
        if (!fs::exists(host_path, error_code)) {
            if (error_code) {
                LOG_ERROR("Cannot inspect mounted file '{}': {}", file, error_code.message());
                return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        if (fs::is_directory(host_path, error_code))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (error_code) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", file, error_code.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }

        LOG_TRACE_IF(log_file_op, "{}: Removing file {} ({})", export_name, file, host_path);
        const auto removed = fs::remove(host_path, error_code);
        if (!removed || error_code) {
            LOG_ERROR("Cannot remove file: {} ({})", file, host_path);
            LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        return 0;
    }
    fs::path protected_relative;
    std::shared_ptr<SavedataAccess> protected_access;
    if (protected_pfs_relative_path(io, file, protected_relative, protected_access))
        return remove_protected_pfs_file(io, protected_access, protected_relative);
    if (is_appmeta_path(file))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto device = device::get_device(file);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", file);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto resolved_path = resolve_path(io, file, vita_fs_path, true);
    if (protected_pfs_relative_path(io, resolved_path, protected_relative, protected_access))
        return remove_protected_pfs_file(io, protected_access, protected_relative);
    if (is_appmeta_path(resolved_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", translated_path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto emulated_path = find_host_path(io, device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio));
    if (overlaps_savedata_mount(io, emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!fs::exists(emulated_path) || fs::is_directory(emulated_path)) {
        LOG_ERROR("File does not exist at path: {} (target path: {})", emulated_path, file);
    }

    LOG_TRACE_IF(log_file_op, "{}: Removing file {} ({})", export_name, file, device::construct_normalized_path(device, translated_path));

    std::error_code error_code{};
    const auto res = fs::remove(emulated_path, error_code);

    if (!res || error_code.value()) {
        LOG_ERROR("Cannot remove file: {} ({})", file, device::construct_normalized_path(device, translated_path));
        LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

int rename(IOState &io, const char *old_name, const char *new_name, const fs::path &vita_fs_path, const char *export_name) {
    const std::string relative_old_path = resolve_trophy_relative_path(io, old_name);
    const std::string relative_new_path = resolve_trophy_relative_path(io, new_name);
    old_name = relative_old_path.c_str();
    new_name = relative_new_path.c_str();
    fs::path old_protected_relative;
    fs::path new_protected_relative;
    std::shared_ptr<SavedataAccess> old_protected_access;
    std::shared_ptr<SavedataAccess> new_protected_access;
    const bool old_protected_pfs = protected_pfs_relative_path(io, old_name, old_protected_relative, old_protected_access);
    const bool new_protected_pfs = protected_pfs_relative_path(io, new_name, new_protected_relative, new_protected_access);
    if (old_protected_pfs || new_protected_pfs) {
        if (!old_protected_pfs || !new_protected_pfs || old_protected_access != new_protected_access)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        return rename_protected_pfs_file(io, old_protected_access, old_protected_relative, new_protected_relative);
    }
    if (is_appmeta_path(old_name) || is_appmeta_path(new_name))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto old_device = device::get_device(old_name);
    if (old_device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", old_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    auto new_device = device::get_device(new_name);
    if (new_device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", new_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto resolved_old_path = resolve_path(io, old_name, vita_fs_path, true);
    const auto resolved_new_path = resolve_path(io, new_name, vita_fs_path, true);
    const bool old_resolved_protected = protected_pfs_relative_path(io, resolved_old_path, old_protected_relative, old_protected_access);
    const bool new_resolved_protected = protected_pfs_relative_path(io, resolved_new_path, new_protected_relative, new_protected_access);
    if (old_resolved_protected || new_resolved_protected) {
        if (!old_resolved_protected || !new_resolved_protected || old_protected_access != new_protected_access)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
        return rename_protected_pfs_file(io, old_protected_access, old_protected_relative, new_protected_relative);
    }
    if (is_appmeta_path(resolved_old_path) || is_appmeta_path(resolved_new_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    old_device = device::get_device(resolved_old_path);
    const auto translated_old_path = translate_path(resolved_old_path.c_str(), old_device, io.device_paths);
    if (translated_old_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", old_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    new_device = device::get_device(resolved_new_path);
    const auto translated_new_path = translate_path(resolved_new_path.c_str(), new_device, io.device_paths);
    if (translated_new_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", new_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto emulated_old_path = device::construct_emulated_path(old_device, translated_old_path, vita_fs_path, io.redirect_stdio);
    if (overlaps_savedata_mount(io, emulated_old_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!fs::exists(emulated_old_path)) {
        LOG_ERROR("File does not exist at path: {} (target path: {})", emulated_old_path, old_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto emulated_new_path = device::construct_emulated_path(new_device, translated_new_path, vita_fs_path, io.redirect_stdio);
    if (overlaps_savedata_mount(io, emulated_new_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    LOG_TRACE_IF(log_file_op, "{}: Renaming file {} to {} ({} to {})", export_name, old_name, new_name, emulated_old_path, emulated_new_path);

    std::error_code error_code{};
    fs::rename(emulated_old_path, emulated_new_path, error_code);

    if (error_code.value()) {
        LOG_ERROR("Cannot rename file: {} to {} ({} to {})", old_name, new_name, emulated_old_path, emulated_new_path);
        LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

SceUID open_dir(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name) {
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto candidates = is_appmeta_path(path) ? std::vector<std::string>{ path } : resolve_overlay_paths(io, path, vita_fs_path, false, 0, 0xFF, true);
    std::vector<DirPtr> opened;
    fs::path dir_path;
    std::string mounted_path;
    std::shared_ptr<void> mount_lease;
    auto mount_scope = vfs::MountScope::Application;
    for (const auto &candidate : candidates) {
        std::vector<fs::path> host_paths;
        if (is_appmeta_path(candidate)) {
            std::lock_guard lock(io.appmeta_mutex);
            const auto mount = io.mounts.get_directory(mounted_path_key(io, candidate));
            if (mount) {
                mount_lease = mount->lease;
                mount_scope = mount->scope;
                mounted_path = candidate;
            }
        }
        if (is_appmeta_path(candidate)) {
            host_paths = appmeta_host_paths(io, candidate.c_str());
        } else {
            const auto unresolved = expand_unresolved_path(io, candidate.c_str(), vita_fs_path);
            if (!unresolved.empty())
                host_paths.push_back(find_host_path(io, unresolved));
        }
        for (const auto &candidate_path : host_paths) {
            if (!fs::exists(candidate_path))
                continue;
            if (!fs::is_directory(candidate_path)) {
                if (opened.empty()) {
                    LOG_ERROR("Not a directory: {} (target path: {})", candidate_path, path);
                    return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                }
                break;
            }
            auto dir = create_shared_dir(candidate_path);
            if (!dir) {
                const std::error_code error(errno, std::generic_category());
                LOG_ERROR("Failed to open directory at: {} (target path: {}): {}", candidate_path, path, error.message());
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            }
            if (opened.empty())
                dir_path = candidate_path;
            opened.push_back(std::move(dir));
        }
    }
    if (opened.empty()) {
        LOG_ERROR("Directory does not exist (target path: {})", path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    std::string normalized = path;
    if (!is_appmeta_path(path)) {
        auto device = device::get_device(path);
        const auto translated_path = translate_path(path, device, io.device_paths);
        normalized = device::construct_normalized_path(device, translated_path);
    }
    auto dir = std::make_shared<DirStats>(mounted_path.empty() ? path : mounted_path.c_str(), normalized, dir_path, std::move(opened));
    dir->hold_mount(std::move(mount_lease));
    dir->set_mount_scope(mount_scope);
    SceUID fd;
    {
        std::lock_guard lock(io.fd_mutex);
        fd = io.next_fd++;
        io.dir_entries.emplace(fd, std::move(dir));
    }

    LOG_TRACE_IF(log_file_op, "{}: Opening dir {} ({}), fd: {}", export_name, path, normalized, log_hex(fd));

    return fd;
}

SceUID read_dir(IOState &io, const SceUID fd, SceIoDirent *dent, const fs::path &vita_fs_path, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    assert(dent != nullptr);

    memset(dent->d_name, '\0', sizeof(dent->d_name));

    std::shared_ptr<DirStats> dir;
    {
        std::lock_guard lock(io.fd_mutex);
        const auto entry = io.dir_entries.find(fd);
        if (entry != io.dir_entries.end())
            dir = entry->second;
    }
    // Refuse any fd that is not explicitly a directory
    if (!dir || !dir->is_directory())
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    while (true) {
        std::string name;
        {
            std::lock_guard lock(dir->mutex);
            do {
                const auto entry = dir->get_dir_ptr();
                if (!entry)
                    return 0;
                name = get_file_in_dir(entry);
            } while (name == "." || name == ".." || !dir->add_entry(string_utils::tolower(name)));
        }
        auto file_path = std::string(dir->get_vita_loc());
        if (!file_path.ends_with('/'))
            file_path += '/';
        file_path += name;
        if (is_appmeta_path(file_path) && appmeta_host_path(io, file_path.c_str()).empty())
            continue;
        dent->d_name[name.copy(dent->d_name, sizeof(dent->d_name) - 1)] = '\0';
        LOG_TRACE_IF(log_file_op, "{}: Reading entry {} of fd: {}", export_name, file_path, log_hex(fd));
        if (stat_file(io, file_path.c_str(), &dent->d_stat, vita_fs_path, export_name) < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);
        return 1;
    }
}

int create_dir(IOState &io, const char *dir, int mode, const fs::path &vita_fs_path, const char *export_name, const bool recursive) {
    const std::string relative_path = resolve_trophy_relative_path(io, dir);
    dir = relative_path.c_str();
    fs::path protected_relative;
    std::shared_ptr<SavedataAccess> protected_access;
    if (protected_pfs_relative_path(io, dir, protected_relative, protected_access)) {
        const auto host = appmeta_host_path(io, dir, true);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (fs::exists(host)) {
            if (recursive && fs::is_directory(host))
                return 0;
            return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        }
        if (!recursive && !fs::exists(host.parent_path()))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        return mutate_protected_pfs(io, protected_access, [&](pfsmgr::PfsSession &session) {
            session.create_directories(protected_relative);
        });
    }
    if (is_appmeta_path(dir))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto device = device::get_device(dir);
    const auto resolved_path = resolve_path(io, dir, vita_fs_path, true);
    if (protected_pfs_relative_path(io, resolved_path, protected_relative, protected_access)) {
        const auto host = appmeta_host_path(io, resolved_path.c_str(), true);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (fs::exists(host)) {
            if (recursive && fs::is_directory(host))
                return 0;
            return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        }
        if (!recursive && !fs::exists(host.parent_path()))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        return mutate_protected_pfs(io, protected_access, [&](pfsmgr::PfsSession &session) {
            session.create_directories(protected_relative);
        });
    }
    if (is_appmeta_path(resolved_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Failed to translate path: {}", dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto emulated_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
    if (overlaps_savedata_mount(io, emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (recursive)
        return fs::create_directories(emulated_path);
    if (fs::exists(emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);

    auto parent_path = emulated_path.parent_path();
    if (!emulated_path.has_filename())
        parent_path = parent_path.parent_path();
    if (!fs::exists(parent_path)) // Vita cannot recursively create directories
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

    LOG_TRACE_IF(log_file_op, "{}: Creating new dir {} ({})", export_name, dir, device::construct_normalized_path(device, translated_path));

    if (!fs::create_directory(emulated_path)) {
        LOG_ERROR("Failed to create directory at {} (target path: {})", emulated_path, dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

int close_dir(IOState &io, const SceUID fd, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);

    DirEntries::node_type dir;
    {
        std::lock_guard lock(io.fd_mutex);
        dir = io.dir_entries.extract(fd);
    }

    LOG_TRACE_IF(log_file_op, "{}: Closing dir fd: {}", export_name, log_hex(fd));

    if (dir.empty())
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    return 0;
}

int remove_dir(IOState &io, const char *dir, const fs::path &vita_fs_path, const char *export_name) {
    const std::string relative_path = resolve_trophy_relative_path(io, dir);
    dir = relative_path.c_str();
    fs::path protected_relative;
    std::shared_ptr<SavedataAccess> protected_access;
    if (protected_pfs_relative_path(io, dir, protected_relative, protected_access))
        return remove_protected_pfs_file(io, protected_access, protected_relative);
    if (is_appmeta_path(dir))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto device = device::get_device(dir);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto resolved_path = resolve_path(io, dir, vita_fs_path, true);
    if (protected_pfs_relative_path(io, resolved_path, protected_relative, protected_access))
        return remove_protected_pfs_file(io, protected_access, protected_relative);
    if (is_appmeta_path(resolved_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    LOG_TRACE_IF(log_file_op, "{}: Removing dir {} ({})", export_name, dir, device::construct_normalized_path(device, translated_path));

    const auto emulated_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
    if (overlaps_savedata_mount(io, emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (!fs::remove_all(emulated_path)) {
        LOG_ERROR("Cannot remove dir: {} ({})", dir, device::construct_normalized_path(device, translated_path));
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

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
#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>
#include <pfsmgr/functions.h>
#include <rtc/rtc.h>
#include <util/log.h>
#include <util/preprocessor.h>
#include <util/self_auth_info.h>
#include <util/string_utils.h>
#include <vfs/appmeta.h>
#include <vfs/mounts.h>

#include <spdlog/fmt/bin_to_hex.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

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
static fs::path appmeta_host_path(IOState &io, const char *path, bool allow_missing_savedata_leaf = false, bool allow_missing_writable_leaf = false);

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

static std::vector<fs::path> appmeta_host_paths(IOState &io, const char *path, bool allow_missing_savedata_leaf = false, bool allow_missing_writable_leaf = false) {
    return vfs::resolve_mount_paths(io, path, allow_missing_savedata_leaf, allow_missing_writable_leaf,
        [&io](const fs::path &candidate) { return find_host_path(io, candidate); });
}

static fs::path appmeta_host_path(IOState &io, const char *path, bool allow_missing_savedata_leaf, bool allow_missing_writable_leaf) {
    return vfs::resolve_mount_path(io, path, allow_missing_savedata_leaf, allow_missing_writable_leaf,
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

bool read_app_file(FileBuffer &buf, const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path,
    const std::string &title_id, const bool use_shell_cache, const fs::path &license_file,
    const std::string &content_id, const std::optional<std::array<uint8_t, 16>> &license_key) {
    const auto id = title_id.empty() ? fs::path(app_path).filename().string() : title_id;
    if (use_shell_cache) {
        const auto relative = vfs_file_path.lexically_relative("sce_sys");
        const auto cached = get_shell_cache_file(vita_fs_path, app_path, id, relative);
        if (!cached.empty()) {
            if (fs_utils::read_data(cached, buf))
                return true;
            LOG_ERROR("Cannot read shell appmeta resource for '{}' at {}", id, cached);
        }
    }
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
    const auto app_device = device::get_device(app_path);
    const bool supported_app_device = app_device == VitaIoDevice::ux0 || app_device == VitaIoDevice::pd0;
    const fs::path relative_app_path = supported_app_device ? fs::path(device::remove_device_from_path(app_path, app_device)) : fs::path{};
    const bool protected_app_candidate = supported_app_device && relative_app_path == fs::path("app") / id
        && !id.empty() && id.size() <= 32
        && std::all_of(id.begin(), id.end(), [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
           });
    if (protected_app_candidate) {
        const auto app = device::construct_emulated_path(app_device, relative_app_path, vita_fs_path);
        const auto device_root = app.parent_path().parent_path();
        bool protected_base = false;
        bool protected_patch = false;
        if (!pfsmgr::has_databases(app, protected_base)
            || !pfsmgr::has_databases(device_root / "patch" / id, protected_patch))
            return false;
        if (protected_base || protected_patch) {
            if (vfs_file_path.empty() || vfs_file_path.has_root_path()
                || std::any_of(vfs_file_path.begin(), vfs_file_path.end(), [](const fs::path &component) {
                       return component.empty() || component == "." || component == "..";
                   })) {
                LOG_ERROR("Invalid application resource path '{}' for '{}'", vfs_file_path, id);
                return false;
            }
            IOState io{};
            io.app_path = app_path;
            io.title_id = id;
#ifndef _WIN32
            io.case_isens_find_enabled = true;
#endif
            init_device_paths(io, vita_fs_path);
            std::string mount_point;
            if (!vfs::mount_readonly_game_data(io, app, id, false, mount_point, {}, license_file, content_id, license_key)) {
                LOG_ERROR("Cannot mount game data to read '{}' for '{}'", vfs_file_path, id);
                return false;
            }
            struct MountGuard {
                IOState &io;
                const std::string &point;
                bool mounted = true;
                ~MountGuard() {
                    if (mounted && !unmount_game_data(io, point))
                        LOG_ERROR("Cannot unmount game data '{}'", point);
                }
            } mount{ io, mount_point };
            const auto path = mount_point + "/" + vfs_file_path.generic_string();
            const bool read = read_file_to_buffer(io, path.c_str(), vita_fs_path, buf, "read_app_file");
            if (!unmount_game_data(io, mount_point)) {
                LOG_ERROR("Cannot unmount game data '{}' after reading '{}'", mount_point, vfs_file_path);
                return false;
            }
            mount.mounted = false;
            return read;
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
    const fs::path ur0{ vita_fs_path / "ur0" };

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
    // The directories the AppMgr mounts hand out
    fs::create_directories(ux0 / "calendar");
    fs::create_directories(ux0 / "book");
    fs::create_directories(vita_fs_path / "tm0" / "nphome");
    fs::create_directories(ux0 / "mms" / "photo");
    fs::create_directories(ux0 / "mms" / "music");
    fs::create_directories(ux0 / "mms" / "video");
    fs::create_directories(ux0 / "pspemu");
    fs::create_directories(ur0 / "temp" / "sqlite");
    fs::create_directories(ur0 / "temp" / "attach");
    fs::create_directories(ur0 / "temp" / "checkout");
    fs::create_directories(ur0 / "temp" / "webbrowser");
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
        io.std_files.clear();
        io.dir_entries.clear();
        io.tty_files.clear();
        if (io.std_files.empty() && io.dir_entries.empty())
            io.next_fd = 1;
    }

    io.device_paths = {};
    io.addcont.clear();
    io.content_id.clear();
    io.savedata.clear();
    io.safe_memory_size = safe_memory::default_size;
    io.safe_memory_cache.reset();
    io.safe_memory_cache_file_exists = false;
    io.title_id.clear();
    io.app_path.clear();

    io.cachemap.clear();

    {
        std::lock_guard<std::mutex> lock(io.overlay_mutex);
        io.overlays.clear();
        io.next_overlay_id = 1;
        io.app_overlay_id = -1;
        io.repatch_overlay_id = -1;
        io.readdcont_overlay_id = -1;
        io.manual_repatch_overlay_id = -1;
        io.manual_repatch_source.clear();
    }
}

static void init_savedata_device_path(IOState &io) {
    io.device_paths.savedata0 = io.app_path == "vs0:vsh/shell" || io.savedata.empty()
        ? std::string{}
        : "user/" + io.user_id + "/savedata/" + io.savedata;
}

static std::optional<std::pair<std::string, fs::path>> find_repatch_directory(const fs::path &vita_fs_path,
    const std::string_view folder, const std::string &title_id) {
    if (title_id.empty() || title_id == "." || title_id == ".."
        || title_id.find_first_of("\\/:") != std::string::npos)
        return std::nullopt;
    static constexpr std::array<std::string_view, 5> devices{ "ux0", "uma0", "imc0", "grw0", "xmc0" };
    for (const auto device : devices) {
        const std::string device_name(device);
        const std::string folder_name(folder);
        const auto device_root = vita_fs_path / device_name;
        const auto folder_root = device_root / folder_name;
        const auto candidate = vita_fs_path / device_name / folder_name / title_id;
        if (!is_plain_component(device_root) || !is_plain_component(folder_root) || !is_plain_component(candidate))
            continue;
        std::error_code ec;
        if (fs::is_directory(candidate, ec))
            return std::pair<std::string, fs::path>{ device_name + ":/" + folder_name + "/" + title_id + "/", candidate };
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            LOG_WARN("Cannot inspect rePatch directory '{}': {}", candidate, ec.message());
    }
    return std::nullopt;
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
        std::erase_if(io.overlays, [&](const FiosOverlay &overlay) {
            return overlay.id == io.app_overlay_id || overlay.id == io.repatch_overlay_id || overlay.id == io.readdcont_overlay_id
                || overlay.id == io.manual_repatch_overlay_id;
        });
        io.app_overlay_id = -1;
        io.repatch_overlay_id = -1;
        io.readdcont_overlay_id = -1;
        io.manual_repatch_overlay_id = -1;
        io.manual_repatch_source.clear();
    }
    const bool user_app = app_device != VitaIoDevice::vs0 && !io.title_id.empty();
    const bool has_patch = user_app && fs::is_directory(vita_fs_path / "ux0" / "patch" / io.title_id);
    if (has_patch) {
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
    const auto repatch_directory = user_app ? find_repatch_directory(vita_fs_path, "rePatch", io.title_id) : std::nullopt;
    if (repatch_directory) {
        SceFiosProcessOverlay overlay{};
        overlay.type = SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT;
        overlay.order = 0x85;
        const auto dst = has_patch ? "ux0:/patch/" + io.title_id + "/" : "app0:/";
        const auto &src = repatch_directory->first;
        if (dst.size() >= sizeof(overlay.dst) || src.size() >= sizeof(overlay.src)) {
            LOG_ERROR("Cannot mount rePatch for '{}': path is too long", io.title_id);
            return;
        }
        std::strcpy(overlay.dst, dst.c_str());
        std::memcpy(overlay.src, src.c_str(), src.size() + 1);
        io.repatch_overlay_id = create_overlay(io, &overlay);
    }
    const auto readdcont_directory = user_app ? find_repatch_directory(vita_fs_path, "reAddcont", io.title_id) : std::nullopt;
    if (readdcont_directory) {
        SceFiosProcessOverlay overlay{};
        overlay.type = SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT;
        overlay.order = 0x85;
        const auto &src = readdcont_directory->first;
        if (src.size() >= sizeof(overlay.src)) {
            LOG_ERROR("Cannot mount reAddcont for '{}': path is too long", io.title_id);
            return;
        }
        std::strcpy(overlay.dst, "addcont0:/");
        std::memcpy(overlay.src, src.c_str(), src.size() + 1);
        io.readdcont_overlay_id = create_overlay(io, &overlay);
    }
}

bool init_savedata_app_path(IOState &io, const fs::path &vita_fs_path, const std::function<pfsmgr::SavedataIdentity()> &identity_provider) {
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
            const auto identity = identity_provider();
            pfsmgr::create_savedata(savedata_game_path, { io.savedata, io.title_id, identity.open_psid, identity.account_id });
            LOG_INFO("Created protected savedata for '{}' using the configured identity", io.title_id);
        } else if (pfsmgr::migrate_savedata(savedata_game_path, io.title_id, identity_provider)) {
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

    // The user directories the AppMgr mounts hand out
    const fs::path ur0_user_id_path{ vita_fs_path / "ur0" / "user" / io.user_id };
    fs::create_directories(ur0_user_id_path / "psnfriend");
    fs::create_directories(ur0_user_id_path / "psnmsg");
    fs::create_directories(ur0_user_id_path / "near");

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

bool find_case_isens_path(IOState &io, const VitaIoDevice &device, const fs::path &translated_path, const fs::path &system_path) {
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

    // A name the host can't hold isn't found
    std::error_code error;
    if (!fs::exists(final_path, error))
        return false;

    for (fs::recursive_directory_iterator file(final_path, error), end; !error && file != end; file.increment(error)) {
        io.cachemap.emplace(string_utils::tolower(file->path().string()), file->path().string());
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
        if (device_paths.savedata0.empty())
            return {};
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.savedata0);
        device = VitaIoDevice::ux0;
        break;
    case VitaIoDevice::savedata1:
        return {};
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

    // An empty relative path names the root of the device.
    if (!relative_path.empty() && (relative_path.front() == '/' || relative_path.front() == '\\'))
        relative_path.erase(0, 1);

    if (relative_path.empty())
        return ".";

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
    if (translated_path.empty() || (device == VitaIoDevice::savedata0 && io.device_paths.savedata0.empty()))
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
        if ((std::string_view(path).starts_with("savedata0:")
                && io.virtual_pfs_mounts.contains({ vfs::MountType::SaveData, "savedata0:" }))
            || (std::string_view(path).starts_with("savedata1:")
                && io.virtual_pfs_mounts.contains({ vfs::MountType::SaveData, "savedata1:" }))) {
            LOG_WARN("Cannot expose protected savedata as a host path: '{}'", path);
            return {};
        }
    }
    if (is_appmeta_path(path)) {
        const auto host = appmeta_host_path(io, path);
        if (!host.empty()) {
            const auto resolved = game_data_layer(io, path, host);
            if (!resolved || (resolved->layer && resolved->layer->mode() == pfsmgr::Mode::Mode5)) {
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

static std::shared_ptr<DirStats> find_dir(const IOState &io, const SceUID fd) {
    std::lock_guard lock(io.fd_mutex);
    const auto dir = io.dir_entries.find(fd);
    return dir == io.dir_entries.end() ? nullptr : dir->second;
}

// The error of a file call on a descriptor that names no open file: files and directories are one
// kind of handle, so a directory gives EISDIR and anything else EBADF
static int not_a_file(const IOState &io, const SceUID fd) {
    return find_dir(io, fd) ? SCE_ERROR_ERRNO_EISDIR : SCE_ERROR_ERRNO_EBADF;
}

// The error of a directory call on a descriptor that names no open directory
static int not_a_dir(const IOState &io, const SceUID fd) {
    return find_file(io, fd) ? SCE_ERROR_ERRNO_ENOTDIR : SCE_ERROR_ERRNO_EBADF;
}

static int host_open_error(const int error) {
    switch (error) {
    case ENOENT: return SCE_ERROR_ERRNO_ENOENT;
    case EACCES: return SCE_ERROR_ERRNO_EACCES;
    case EMFILE: return SCE_ERROR_ERRNO_EMFILE;
    case EEXIST: return SCE_ERROR_ERRNO_EEXIST;
    case ENOMEM: return SCE_ERROR_ERRNO_ENOMEM;
    case ENOSPC: return SCE_ERROR_ERRNO_ENOSPC;
    case ENAMETOOLONG: return SCE_ERROR_ERRNO_ENAMETOOLONG;
    default: return SCE_ERROR_ERRNO_EIO;
    }
}

// An open needs an access mode, and APPEND and TRUNC need write access
static bool open_access_refused(const int flags) {
    const int access = flags & SCE_O_RDWR;
    return access == 0 || (access == SCE_O_RDONLY && (flags & (SCE_O_APPEND | SCE_O_TRUNC)));
}

// The host path of an entry whose name differs from the path only in letter case, or an empty path
static fs::path find_other_case(IOState &io, VitaIoDevice device, const std::string &translated_path, const fs::path &system_path) {
    if (const auto cached = find_in_cache(io, string_utils::tolower(system_path.string())); !cached.empty())
        return cached;
    const bool found = find_case_isens_path(io, device, translated_path, system_path);
    const auto path = find_in_cache(io, string_utils::tolower(system_path.string()));
    return found ? path : fs::path{};
}

// Skips the spaces a guest path may start with
static const char *skip_spaces(const char *path) {
    while (*path == ' ')
        ++path;
    return path;
}

// Unlike ordinary filesystem paths, the app0: mount must start at the
// beginning of the lookup string (or after an accepted dot prefix).
static const char *lookup_path_start(const char *path) {
    const char *trimmed = skip_spaces(path);
    return std::string_view(trimmed).starts_with("app0:") ? path : trimmed;
}

// The longest path in characters, with a '/' after the device name, and the most names after it
constexpr size_t IO_PATH_CHARS_MAX = 259;
constexpr int IO_PATH_NAMES_HELD = 16;
constexpr int IO_PATH_NAMES_MAX = IO_PATH_NAMES_HELD - 1;
// The longest device name, and the longest app0: path after the device name
constexpr size_t IO_DEVICE_NAME_MAX = 30;
constexpr size_t IO_APP0_PATH_MAX = 200;

// The characters a name can't hold, besides the control characters
constexpr std::string_view IO_NAME_BAD_CHARS = ":*?\"<>|";

static bool is_path_separator(const char c) {
    return c == '/' || c == '\\';
}

static bool is_bad_name_char(const char c) {
    return static_cast<unsigned char>(c) < 0x20 || IO_NAME_BAD_CHARS.contains(c);
}

// Skips the "./" names in front of a device name, as in "./app0:/a", which Lua's require makes from
// "./?.lua". On firmware 3.65 a device name other than ux0 must be followed by a separator or end the
// path, else nothing is skipped: ./ux0:data is found, but not ./app0:sce_sys.
static const char *skip_dot_names(const char *path) {
    const char *rest = path;
    while (rest[0] == '.' && is_path_separator(rest[1])) {
        rest++;
        while (is_path_separator(*rest))
            rest++;
    }
    const std::string_view text(rest);
    const size_t colon = text.find(':');
    if (rest == path || colon == std::string_view::npos || colon == 0)
        return path;
    // A prefixed device name is case-sensitive, even on a case-insensitive host.
    if (std::ranges::any_of(text.substr(0, colon), [](char c) { return is_path_separator(c) || (c >= 'A' && c <= 'Z'); }))
        return path;
    if (colon + 1 < text.size() && !is_path_separator(text[colon + 1]) && text.substr(0, colon) != "ux0")
        return path;
    return rest;
}

// Rewrites a path with a '/' after the device name and each run of separators as one '/'
static std::string collapse_separators(const std::string_view text, const size_t colon) {
    std::string collapsed(text.substr(0, colon + 1));
    collapsed += '/';
    for (const char c : text.substr(colon + 1)) {
        if (!is_path_separator(c))
            collapsed += c;
        else if (collapsed.back() != '/')
            collapsed += '/';
    }
    return collapsed;
}

// Counts the characters of text, or gives nothing for a bad lead byte or a sequence cut short
static std::optional<size_t> count_utf8_chars(const std::string_view text) {
    size_t chars = 0;
    for (size_t i = 0; i < text.size(); chars++) {
        const auto first = static_cast<unsigned char>(text[i]);
        const size_t length = first < 0x80 ? 1 : std::countl_one(first);
        if ((first >= 0x80 && first < 0xC2) || first > 0xFD || i + length > text.size())
            return std::nullopt;
        for (size_t j = i + 1; j < i + length; j++) {
            if ((text[j] & 0xC0) != 0x80)
                return std::nullopt;
        }
        i += length;
    }
    return chars;
}

// Drops the dots at the end of a name, a name of dots only is kept
static std::string_view drop_end_dots(const std::string_view name) {
    if (name.find_first_not_of('.') == std::string_view::npos)
        return name;
    return name.substr(0, name.find_last_not_of('.') + 1);
}

// Gives the error of a name, or 0. A name that isn't the last one names a directory.
static int check_name(const std::string_view name, const bool last) {
    if (std::ranges::any_of(name, is_bad_name_char))
        return SCE_ERROR_ERRNO_EINVAL;
    const std::string_view kept = drop_end_dots(name);
    // A directory named only with spaces can't be walked through
    if (!last && kept.find_first_not_of(' ') == std::string_view::npos)
        return SCE_ERROR_ERRNO_ENOMEM;
    // A space at the end is refused when the name has no extension before it
    const std::string_view base = kept.substr(0, kept.find_last_not_of(' ') + 1);
    if (kept.ends_with(' ') && (!base.contains('.') || base.ends_with('.')))
        return SCE_ERROR_ERRNO_EINVAL;
    return 0;
}

// Checks the length, the device name, the number of names and each name of a path, and gives in
// clean the path with its separators collapsed, its "." and ".." names resolved and the dots at the
// end of each name dropped
static int check_path_names(const char *path, std::string &clean) {
    if (is_path_separator(*path))
        return SCE_ERROR_ERRNO_EINVAL;
    const std::string_view text(path);
    const size_t colon = text.find(':');
    if (colon == std::string_view::npos) {
        clean = text;
        return 0;
    }
    const std::string collapsed = collapse_separators(text, colon);
    if (collapsed.size() >= IO_PATH_COPY_MAX)
        return SCE_ERROR_ERRNO_ENOENT;
    const std::optional<size_t> chars = count_utf8_chars(collapsed);
    if (!chars)
        return SCE_ERROR_ERRNO_EINVAL;
    if (*chars > IO_PATH_CHARS_MAX || colon > IO_DEVICE_NAME_MAX)
        return SCE_ERROR_ERRNO_ENAMETOOLONG;
    const VitaIoDevice device = device::get_device(path);
    if (device == VitaIoDevice::app0 && text.substr(0, colon) != "app0")
        return SCE_ERROR_ERRNO_ENODEV;
    // An unknown device gives its own error first
    if (device == VitaIoDevice::_INVALID) {
        clean = text;
        return 0;
    }
    const std::string_view rest = std::string_view(collapsed).substr(colon + 1);
    if (device == VitaIoDevice::app0 && *count_utf8_chars(rest) > IO_APP0_PATH_MAX)
        return SCE_ERROR_ERRNO_ENAMETOOLONG;

    // A "." name is dropped and a ".." name takes back the one before it. The names left are counted
    // at the end, and the walk holds at most IO_PATH_NAMES_HELD of them at any time.
    int names = 0;
    for (const auto part : std::views::split(rest, '/')) {
        const std::string_view name(part.begin(), part.end());
        if (name == "..")
            names = std::max(names - 1, 0);
        else if (!name.empty() && name != "." && ++names >= IO_PATH_NAMES_HELD)
            return SCE_ERROR_ERRNO_EINVAL;
    }
    if (names > IO_PATH_NAMES_MAX)
        return SCE_ERROR_ERRNO_EINVAL;

    // Then each name is checked, and a ".." drops the name before it but not the device name
    clean = collapsed.substr(0, colon + 2);
    for (const auto part : std::views::split(rest, '/')) {
        const std::string_view name(part.begin(), part.end());
        const bool last = part.end() == rest.end();
        if (name.empty() || name == ".")
            continue;
        if (name == "..") {
            if (clean.size() > colon + 2)
                clean.resize(clean.find_last_of('/', clean.size() - 2) + 1);
            continue;
        }
        if (const int error = check_name(name, last); error != 0)
            return error;
        clean += drop_end_dots(name);
        if (!last)
            clean += '/';
    }
    // A separator at the end names nothing more, so "file/" and "file/." name the file
    if (clean.size() > colon + 2 && clean.ends_with('/'))
        clean.pop_back();
    return 0;
}

// The error of a guest path whose device isn't known: EINVAL for a path with no device name and no
// leading '/', ENODEV for one with a device name
static int unknown_device_error(const char *path) {
    if (*path != '/' && *path != '\0' && !std::strchr(path, ':'))
        return SCE_ERROR_ERRNO_EINVAL;
    return std::strchr(path, ':') ? SCE_ERROR_ERRNO_ENODEV : SCE_ERROR_ERRNO_ENOENT;
}

// The host checks of a guest path, false when the host can't hold the name
static bool host_exists(const fs::path &path) {
    std::error_code ignored;
    return fs::exists(path, ignored);
}

static bool host_is_directory(const fs::path &path) {
    std::error_code ignored;
    return fs::is_directory(path, ignored);
}

// Tells if a path goes through a file on its way to the last name, which gives ENOTDIR
static bool goes_through_file(const fs::path &path) {
    for (fs::path parent = path.parent_path(); !parent.empty() && parent != parent.parent_path(); parent = parent.parent_path()) {
        if (host_exists(parent))
            return !host_is_directory(parent);
    }
    return false;
}

// A create mode needs one of the create mode bits and no other
static bool is_valid_create_mode(const int mode) {
    return (mode & SCE_S_CREATE_MASK) != 0 && (mode & ~SCE_S_CREATE_MASK) == 0;
}

void configure_process_io_access(IOState &io, KernelState &kernel, MemState &mem, const uint64_t auth_id) {
    const bool unsafe_homebrew = auth_id == UNSAFE_HOMEBREW_AUTH_ID;
    io.unrestricted_homebrew_root = unsafe_homebrew;
    io.access_level = IOAccessLevel::Game;
    const auto identity = kernel.get_process_identity(mem);
    if (identity && identity->self_auth_info) {
        const uint32_t level = get_self_access_level(*identity->self_auth_info);
        switch (level) {
        case 0x10:
        case 0x20:
        case 0x40:
        case 0x80:
            io.access_level = static_cast<IOAccessLevel>(level);
            LOG_DEBUG("Process {} IO access level {} from SELF", identity->pid, log_hex(level));
            return;
        default:
            LOG_WARN("Process {} has unsupported SELF IO access level {}; using compatibility fallback", identity->pid, log_hex(level));
            break;
        }
    } else {
        LOG_WARN("SELF IO access level unavailable for '{}'; using compatibility fallback", io.app_path);
    }
    if (const auto level = get_homebrew_access_level(auth_id)) {
        io.access_level = static_cast<IOAccessLevel>(*level);
        return;
    }
    if (identity && identity->is_firmware_app())
        io.access_level = IOAccessLevel::System;
}

// Tells if a create or chstat mode makes a read only entry at the caller's access level,
// or returns no value if the mode is invalid.
static std::optional<bool> entry_read_only(const IOState &io, const int mode) {
    if (!io.has_system_io_access()) {
        switch (mode & (SCE_S_IRUSR | SCE_S_IWUSR)) {
        case SCE_S_IRUSR | SCE_S_IWUSR: return false;
        case SCE_S_IRUSR: return true;
        default: return std::nullopt;
        }
    }
    switch (mode & (SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRUSR | SCE_S_IWUSR | SCE_S_IRSYS | SCE_S_IWSYS)) {
    case SCE_S_IRUSR | SCE_S_IWUSR | SCE_S_IRSYS | SCE_S_IWSYS:
    case SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRUSR | SCE_S_IWUSR | SCE_S_IRSYS | SCE_S_IWSYS:
    case SCE_S_IRUSR | SCE_S_IRSYS | SCE_S_IWSYS:
    case SCE_S_IRSYS | SCE_S_IWSYS:
    case SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRSYS | SCE_S_IWSYS: return false;
    case SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRUSR | SCE_S_IRSYS | SCE_S_IWSYS:
    case SCE_S_IRUSR | SCE_S_IRSYS:
    case SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRUSR | SCE_S_IRSYS:
    case SCE_S_IRSYS:
    case SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_IRSYS: return true;
    default: return std::nullopt;
    }
}

// Tells if an entry is read only, which is its host owner write bit being clear
static bool is_read_only(const fs::path &host_path) {
    std::error_code error;
    return (fs::status(host_path, error).permissions() & fs::perms::owner_write) == fs::perms::none;
}

// Sets or clears the read only attribute of an entry, a read only entry loses every host write bit so that Windows marks it too
static int set_read_only(const fs::path &host_path, const bool read_only) {
    if (is_read_only(host_path) == read_only)
        return 0;
    std::error_code error;
    if (read_only)
        fs::permissions(host_path, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove, error);
    else
        fs::permissions(host_path, fs::perms::owner_write, fs::perm_options::add, error);
    return error ? host_open_error(error.default_error_condition().value()) : 0;
}

// Tells if an entry is a link, the remove calls never change the mode of its target
// Removes a file or an empty directory, giving a read only entry its write bit back for one more try
// since Windows refuses to remove it, links and junctions are never touched
static bool remove_entry(const fs::path &host_path, std::error_code &error) {
    if (fs::remove(host_path, error))
        return true;
    std::error_code type_error;
    const fs::file_type type = fs::symlink_status(host_path, type_error).type();
    if ((type != fs::file_type::regular && type != fs::file_type::directory) || !is_read_only(host_path))
        return false;
    set_read_only(host_path, false);
    if (fs::remove(host_path, error))
        return true;
    set_read_only(host_path, true);
    return false;
}

// Sets the read only attribute of a file and of its open descriptors together
static int set_read_only_with_open_files(IOState &io, const fs::path &host_path, const bool read_only) {
    // The write lock keeps a write from passing the check while the bit changes
    const std::lock_guard write_lock(io.write_mutex);
    const std::lock_guard lock(io.fd_mutex);
    if (const int error = set_read_only(host_path, read_only); error != 0)
        return error;
    // A descriptor opened through another spelling of the path names the same file
    for (const auto &[fd, file] : io.std_files) {
        std::error_code ignored;
        if (fs::equivalent(file->get_system_location(), host_path, ignored))
            file->read_only = read_only;
    }
    return 0;
}

// Gives EACCES when an entry is read only, every entry allows reads and chstat
static int check_write_access(const fs::path &host_path) {
    return is_read_only(host_path) ? SCE_ERROR_ERRNO_EACCES : 0;
}

// Tells if a device is a read only mount, which refuses every change
static bool is_read_only_mount(const VitaIoDevice device) {
    return device == VitaIoDevice::app0 || device == VitaIoDevice::addcont0;
}

// Tells if creating or removing directly in the device root is refused
static bool has_read_only_root(const VitaIoDevice device) {
    switch (device) {
    case VitaIoDevice::gro0:
    case VitaIoDevice::grw0:
    case VitaIoDevice::imc0:
    case VitaIoDevice::os0:
    case VitaIoDevice::pd0:
    case VitaIoDevice::sa0:
    case VitaIoDevice::tm0:
    case VitaIoDevice::ud0:
    case VitaIoDevice::uma0:
    case VitaIoDevice::ur0:
    case VitaIoDevice::ux0:
    case VitaIoDevice::vd0:
    case VitaIoDevice::vs0:
    case VitaIoDevice::xmc0:
        return true;
    default:
        return false;
    }
}

// The separators translate_path accepts in a guest path
static constexpr std::string_view PATH_SEPARATORS = "/\\";

// The part of a guest path that translate_path resolves, which starts at the last of its nested device names
static const char *resolved_guest_path(const char *path) {
    while (const char *rest = std::strchr(path, ':')) {
        rest++;
        if (*rest == '/')
            rest++;
        if (device::get_device(rest) == VitaIoDevice::_INVALID)
            break;
        path = rest;
    }
    return path;
}

// Counts the names in a resolved guest path after its device, skipping the empty and "." ones and going up for ".." like the host lookup
static int path_depth(std::string_view path) {
    path.remove_prefix(path.find(':') + 1);
    int depth = 0;
    while (!path.empty()) {
        const size_t end = std::min(path.find_first_of(PATH_SEPARATORS), path.size());
        const std::string_view name = path.substr(0, end);
        if (name == "..")
            depth = std::max(depth - 1, 0);
        else if (!name.empty() && name != ".")
            depth++;
        path.remove_prefix(std::min(end + 1, path.size()));
    }
    return depth;
}

// Gives EACCES when the directory that holds an entry can't be written, a read only mount included,
// and a device root at game level
static int check_parent_access(const IOState &io, const char *path, const fs::path &host_path) {
    path = resolved_guest_path(path);
    const VitaIoDevice device = device::get_device(path);
    if (is_read_only_mount(device) || (!io.can_modify_device_root() && has_read_only_root(device) && path_depth(path) <= 1))
        return SCE_ERROR_ERRNO_EACCES;
    const fs::path parent = host_path.has_filename() ? host_path.parent_path() : host_path.parent_path().parent_path();
    return check_write_access(parent);
}

// Tells if a guest path names a read only device root
static bool is_read_only_root(const char *path) {
    path = resolved_guest_path(path);
    return has_read_only_root(device::get_device(path)) && path_depth(path) == 0;
}

// The st_mode permissions of an entry
static SceMode entry_permissions(const IOState &io, const char *path, const bool host_read_only) {
    if (io.has_system_io_access() && host_read_only)
        return IO_MODE_MOUNT_READ_ONLY;
    if (is_read_only_mount(device::get_device(resolved_guest_path(path))))
        return IO_MODE_MOUNT_READ_ONLY;
    if (is_read_only_root(path) || host_read_only)
        return IO_MODE_READ_ONLY;
    return IO_MODE_WRITABLE;
}

SceUID open_file(IOState &io, const char *path, const int flags, const SceMode mode, const fs::path &vita_fs_path, const char *export_name, bool quiet_missing_mount, const char *display_path_override) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    const std::string requested_path(path);
    const std::string original_display_path = display_path_override ? display_path_override : requested_path;
    const auto reject_invalid_arguments = [&](const char *reason) -> SceUID {
        LOG_WARN("_sceIoOpen rejected request: path='{}', flags={}, mode={} ({})", path, log_hex(flags), log_hex(mode), reason);
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    };
    const char *trimmed = lookup_path_start(path);
    path = skip_dot_names(trimmed);
    const bool prefixed = path != trimmed;
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    std::string clean_path;
    if (const int error = check_path_names(path, clean_path); error != 0) {
        if (error == SCE_ERROR_ERRNO_EINVAL)
            return reject_invalid_arguments("invalid guest path");
        return IO_ERROR(error);
    }
    // A device root isn't a file. On firmware 3.65 opening ux0:'s gives ENODEV, and app0:'s gives
    // ENOENT, or ENODEV with "./" in front.
    if (clean_path == "ux0:/" || (prefixed && clean_path == "app0:/"))
        return IO_ERROR(SCE_ERROR_ERRNO_ENODEV);
    if (clean_path == "app0:/")
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    path = clean_path.c_str();
    if (is_appmeta_path(path)) {
        std::string display_path(original_display_path);
        std::string normalized_app_path(path);
        std::string normalized_source_path = display_path;
        if (export_name == std::string_view("read_app_file")) {
            const auto colon = display_path.find(':');
            if (colon != std::string::npos && std::string_view(display_path).starts_with("gp"))
                normalized_source_path = "app0" + display_path.substr(colon);
        }
        const std::string_view normalized_source_view(normalized_source_path);
        if (normalized_source_view.starts_with("app0:") || normalized_source_view.starts_with("savedata0:")
            || normalized_source_view.starts_with("savedata1:") || normalized_source_view.starts_with("addcont0:")) {
            auto normalized_device = device::get_device(normalized_source_path);
            const auto translated_app_path = translate_path(normalized_source_path.c_str(), normalized_device, io.device_paths);
            if (!translated_app_path.empty())
                normalized_app_path = device::construct_normalized_path(normalized_device, translated_app_path);
        } else if (const auto colon = normalized_app_path.find(':'); colon != std::string::npos) {
            const std::lock_guard lock(io.appmeta_mutex);
            const auto mount = normalized_app_path.substr(0, colon + 1);
            auto resolved_mount = mount;
            for (size_t i = 0; i <= io.virtual_pfs_mounts.size(); ++i) {
                auto next_mount = resolve_mount_alias(io, resolved_mount);
                if (next_mount == resolved_mount)
                    break;
                resolved_mount = std::move(next_mount);
            }
            normalized_app_path = resolved_mount + normalized_app_path.substr(colon + 1);
            if (resolved_mount.starts_with("PD")) {
                if (mount.starts_with("tm")) {
                    const auto theme_mount = io.mounts.get_directory(resolved_mount);
                    if (theme_mount) {
                        const auto theme_relative_path = theme_mount->source.lexically_relative(vita_fs_path / "ux0");
                        if (!theme_relative_path.empty() && *theme_relative_path.begin() != "..") {
                            auto relative_file_path = normalized_app_path.substr(normalized_app_path.find(':') + 1);
                            if (relative_file_path.starts_with('/'))
                                relative_file_path.erase(0, 1);
                            normalized_app_path = device::construct_normalized_path(VitaIoDevice::ux0,
                                fs_utils::path_to_utf8(theme_relative_path / fs::path(relative_file_path)));
                        } else {
                            normalized_app_path = display_path;
                        }
                    } else {
                        normalized_app_path = display_path;
                    }
                } else if (mount == "trophy_dat0:") {
                    const auto trophy_pfs_mount = io.mounts.get_directory(resolved_mount);
                    if (trophy_pfs_mount) {
                        const auto trophy_relative_path = trophy_pfs_mount->source.lexically_relative(vita_fs_path / "ur0");
                        if (!trophy_relative_path.empty() && *trophy_relative_path.begin() != "..") {
                            auto relative_file_path = normalized_app_path.substr(normalized_app_path.find(':') + 1);
                            if (relative_file_path.starts_with('/'))
                                relative_file_path.erase(0, 1);
                            auto normalized_trophy_path = fs_utils::path_to_utf8(trophy_relative_path / fs::path(relative_file_path));
                            std::replace(normalized_trophy_path.begin(), normalized_trophy_path.end(), '\\', '/');
                            normalized_app_path = device::construct_normalized_path(VitaIoDevice::ur0, normalized_trophy_path);
                        } else {
                            normalized_app_path = display_path;
                        }
                    } else {
                        normalized_app_path = display_path;
                    }
                } else {
                    normalized_app_path = display_path;
                }
            }
        }
        if ((flags & (SCE_O_APPEND | SCE_O_TRUNC)) == (SCE_O_APPEND | SCE_O_TRUNC))
            return reject_invalid_arguments("APPEND and TRUNC are mutually exclusive");
        if (open_access_refused(flags))
            return reject_invalid_arguments("invalid access flags");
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
        const auto host = appmeta_host_path(io, path, protected_pfs, (writable_trophy_mount || app_data_mount) && (flags & SCE_O_CREAT));
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        std::error_code ec;
        bool exists = fs::exists(host, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", path, ec.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        ec.clear();
        if (!exists && (flags & SCE_O_CREAT)) {
            const auto read_only = entry_read_only(io, mode);
            if (!is_valid_create_mode(mode) || !read_only)
                return reject_invalid_arguments("invalid create mode");
            if (protected_pfs && *read_only) {
                LOG_ERROR("{}: read-only creation mode on protected savedata is not supported", export_name);
                return IO_ERROR(SCE_ERROR_ERRNO_EUNSUP);
            }
        }
        bool regular_file = fs::is_regular_file(host, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", path, ec.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        auto resolved_layer = game_data_layer(io, path, host);
        if (!resolved_layer)
            return quiet_missing_mount ? SCE_ERROR_ERRNO_ENOENT : IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

        const bool unprotected_app_data_layer = app_data_mount && resolved_layer->layer
            && resolved_layer->layer->mode() == pfsmgr::Mode::Mode20;
        if (app_data_mount && (!resolved_layer->layer || unprotected_app_data_layer) && (flags & SCE_O_CREAT)) {
            if (exists && (flags & SCE_O_EXCL))
                return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
            if (!exists) {
                const int error = create_new_file(host);
                if (error != 0 && (error != EEXIST || (flags & SCE_O_EXCL)))
                    return IO_ERROR(host_open_error(error));
                if (error == 0 && *entry_read_only(io, mode)) {
                    if (const int mode_error = set_read_only_with_open_files(io, host, true); mode_error != 0)
                        return IO_ERROR(mode_error);
                }
                regular_file = true;
            }
        }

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

        const auto &[layer, relative, lease] = *resolved_layer;
        if (layer && !(app_data_mount && !protected_pfs && layer->mode() == pfsmgr::Mode::Mode20)) {
            try {
                auto pfs_file = layer->open_file(relative);
                if (!pfs_file)
                    return quiet_missing_mount ? SCE_ERROR_ERRNO_ENOENT : IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                auto file = std::make_shared<FileStats>(path, host, flags, std::move(pfs_file));
                if (protected_pfs)
                    file->set_savedata_access(protected_access, relative);
                file->hold_mount(lease);
                SceUID fd;
                {
                    const std::lock_guard lock(io.fd_mutex);
                    fd = io.next_fd++;
                    io.std_files.emplace(fd, std::move(file));
                }
                LOG_TRACE_IF(log_file_op, "{}: Opening file {} ({}), fd: {}", export_name, display_path, normalized_app_path, log_hex(fd));
                return fd;
            } catch (const std::runtime_error &error) {
                LOG_ERROR("Cannot open PFS file '{}': {}", path, error.what());
                return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
        }
        auto stream = create_file_with_delete_sharing(host, flags);
        if (!stream)
            return IO_ERROR(host_open_error(errno));
        auto file = std::make_shared<FileStats>(path, path, host, flags, std::move(stream));
        if (flags & SCE_O_TRUNC) {
            const std::lock_guard write_lock(io.write_mutex);
            if (file->truncate(0) != 0)
                return IO_ERROR(host_open_error(errno));
        }
        file->hold_mount(lease);
        SceUID fd;
        {
            const std::lock_guard lock(io.fd_mutex);
            fd = io.next_fd++;
            io.std_files.emplace(fd, std::move(file));
        }
        LOG_TRACE_IF(log_file_op, "{}: Opening file {} ({}), fd: {}", export_name, display_path, normalized_app_path, log_hex(fd));
        return fd;
    }

    auto device = device::get_device(path);
    auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", path);
        return IO_ERROR(unknown_device_error(path));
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
        return open_file(io, resolved_path.c_str(), flags, mode, vita_fs_path, export_name, quiet_missing_mount, original_display_path.c_str());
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
    if (goes_through_file(system_path))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
    // A name finds its entry whatever its letter case, so the checks below see that entry
    if (!host_exists(system_path) && io.case_isens_find_enabled) {
        if (auto other_case = find_other_case(io, device_for_icase, translated_path, system_path); !other_case.empty())
            system_path = std::move(other_case);
    }
    if (host_is_directory(system_path)) {
        LOG_ERROR("Cannot open directory: {}", system_path);
        return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
    }
    if ((flags & (SCE_O_CREAT | SCE_O_EXCL)) == (SCE_O_CREAT | SCE_O_EXCL) && host_exists(system_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);

    if ((flags & (SCE_O_APPEND | SCE_O_TRUNC)) == (SCE_O_APPEND | SCE_O_TRUNC))
        return reject_invalid_arguments("APPEND and TRUNC are mutually exclusive");

    // A create checks the parent before the name, and a parent that can't be written refuses a new
    // file or an emptied one
    const int parent_error = (flags & SCE_O_CREAT) ? check_parent_access(io, path, system_path) : 0;
    // An EXCL create always makes the file itself, so only one of two such opens wins
    const bool exclusive = (flags & (SCE_O_CREAT | SCE_O_EXCL)) == (SCE_O_CREAT | SCE_O_EXCL);
    if (exclusive || !host_exists(system_path)) {
        if (!(flags & SCE_O_CREAT)) {
            LOG_ERROR("Missing file at {} (target path: {})", system_path, path);
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        // A missing parent is found before the parent and the mode are checked
        if (!host_exists(system_path.parent_path()))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (parent_error != 0)
            return IO_ERROR(parent_error);
        if (open_access_refused(flags))
            return reject_invalid_arguments("invalid access flags");
        const auto read_only = entry_read_only(io, mode);
        if (!is_valid_create_mode(mode) || !read_only)
            return reject_invalid_arguments("invalid create mode");
        // The create never empties a file another open made meanwhile
        const int error = create_new_file(system_path);
        if (error != 0 && (error != EEXIST || exclusive))
            return IO_ERROR(host_open_error(error));
        if (error == 0 && *read_only) {
            if (const int mode_error = set_read_only_with_open_files(io, system_path, true); mode_error != 0)
                return IO_ERROR(mode_error);
        }
    } else if ((flags & (SCE_O_CREAT | SCE_O_TRUNC)) == (SCE_O_CREAT | SCE_O_TRUNC) && parent_error != 0)
        return IO_ERROR(parent_error);
    if (open_access_refused(flags))
        return reject_invalid_arguments("invalid access flags");
    // A write open of a read only entry is refused, and a new read only file stays when this refuses it
    if ((flags & SCE_O_WRONLY) && (is_read_only(system_path) || is_read_only_mount(device::get_device(resolved_guest_path(path)))))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    const auto normalized_path = device::construct_normalized_path(device, translated_path);

    auto stream = create_file_with_delete_sharing(system_path, flags);
    if (!stream) {
        const int error = errno;
        LOG_ERROR("Failed to open file {} (target path: {}), host errno {}", system_path, path, error);
        return IO_ERROR(host_open_error(error));
    }
    // Reads go to the host file each time, so a size change by another descriptor is seen at once
    std::setvbuf(stream.get(), nullptr, _IONBF, 0);

    auto file = std::make_shared<FileStats>(path, normalized_path, system_path, flags, std::move(stream));
    // TRUNC empties the file once it is open, so a failed open leaves it as it was
    if (flags & SCE_O_TRUNC) {
        const std::lock_guard write_lock(io.write_mutex);
        // A chstat may have made the file read only since the open checked it
        if (is_read_only(system_path))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        if (file->truncate(0) != 0) {
            const int error = errno;
            LOG_ERROR("Failed to truncate file {} (target path: {}), host errno {}", system_path, path, error);
            return IO_ERROR(host_open_error(error));
        }
    }
    SceUID fd;
    {
        std::lock_guard lock(io.fd_mutex);
        fd = io.next_fd++;
        // Read here, so a chstat that makes the entry read only either sees this file or comes first
        file->read_only = is_read_only(system_path);
        io.std_files.emplace(fd, std::move(file));
    }

    LOG_TRACE_IF(log_file_op, "{}: Opening file {} ({}), fd: {}", export_name, path, normalized_path, log_hex(fd));
    return fd;
}

// A NULL data stands for a buffer that isn't mapped
int read_file(void *data, IOState &io, const SceUID fd, const SceSize size, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (file) {
        std::lock_guard lock(file->mutex);
        if (file->closed)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
        if (!(file->get_open_mode() & SCE_O_RDONLY))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        if (size && !data)
            return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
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
            if (size && !data)
                return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
            std::cin.read(static_cast<char *>(data), size);
            LOG_TRACE_IF(log_file_op && log_file_read, "{}: Reading terminal fd: {}, size: {}", export_name, log_hex(fd), size);
            return size;
        }
        return IO_ERROR_UNK();
    }

    return IO_ERROR(not_a_file(io, fd));
}

// Writes at the stream position and flushes, so the other descriptors of the file see the data at once
static SceSSize write_and_flush(const FileStats &file, const void *data, SceSize size, const char *export_name) {
    const SceOff written = file.write(data, 1, size);
    if (written < 0)
        return IO_ERROR(host_open_error(errno));
    if (std::fflush(file.get_file_pointer()) != 0)
        return IO_ERROR(host_open_error(errno));
    return static_cast<SceSSize>(written);
}

int sync_file(IOState &io, const SceUID fd, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (!file)
        return find_dir(io, fd) ? 0 : IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    const std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (!(file->get_open_mode() & SCE_O_WRONLY))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    LOG_TRACE_IF(log_file_op, "{}: Syncing fd: {}", export_name, log_hex(fd));
    if (file->sync(0) != 0)
        return IO_ERROR(host_open_error(errno));
    return 0;
}

int sync_file(IOState &io, const SceUID fd, const int flag, const char *export_name) {
    // Vita3K has no I/O scheduler or per-mount scheduler ioctl, so use the synchronous VFS backend path.
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (!file)
        return find_dir(io, fd) ? 0 : IO_ERROR(SCE_ERROR_ERRNO_EBADF);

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
    const auto fd = open_file(io, path, SCE_O_RDONLY, 0, vita_fs_path, export_name, quiet_missing_mount);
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
    if (device_path.empty() || colon == 0
        || (colon == std::string::npos && device_path.find_first_of("/\\") != std::string::npos)) {
        LOG_ERROR("{}: invalid device path '{}'", export_name, device_path);
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    if (colon == std::string::npos)
        device_path.push_back(':');
    else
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

SceUID open_file_guest(IOState &io, MemState &mem, Ptr<const char> path, int flags, SceMode mode, const fs::path &vita_fs_path, const char *export_name) {
    std::string value;
    const int result = copy_guest_file_path(mem, path, value, export_name);
    if (result < 0)
        return result;
    const SceUID fd = open_file(io, value.c_str(), flags, mode, vita_fs_path, export_name);
    if (fd == SCE_ERROR_ERRNO_EINVAL)
        LOG_DEBUG("{}: open rejected for '{}', flags={}, mode={}, IO access={}", export_name, value, log_hex(flags), log_hex(mode), log_hex(static_cast<uint32_t>(io.access_level)));
    return fd;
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
    int flags, SceMode mode, Ptr<uint8_t> result, const fs::path &vita_fs_path, const char *export_name) {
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
        auto event = SimpleEventRef::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid);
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
                                              path = std::move(path_value), flags, mode, vita_fs_path, export_name, pin = std::move(pin)]() mutable {
                int64_t open_result;
                try {
                    open_result = open_file(io, path.c_str(), flags, mode, vita_fs_path, export_name);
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
        if (!pin_id) {
            LOG_ERROR("{}: cannot pin guest read buffer {} (size {}, fd {})", export_name, log_hex(data.address()), size, fd);
            return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        const GuestPin pin(mem, pin_id);
        std::vector<uint8_t> buffer(std::max<SceSize>(size, 1));
        const int result = read_file(buffer.data(), io, fd, size, export_name);
        if (result > 0)
            copy_guest(mem, data.address(), buffer.data(), result, true);
        return result;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not allocate guest read buffer or pin", export_name);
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
        const SceSSize result = write ? pwrite_file(io, fd, buffer.data(), size, offset, export_name)
                                      : pread_file(io, fd, buffer.data(), size, offset, export_name);
        if (result < 0)
            return result;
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

static SceUID create_overlay_in_list_locked(std::vector<FiosOverlay> &overlays, SceUID &next_overlay_id, SceFiosProcessOverlay *fios_overlay) {
    FiosOverlay overlay{
        .id = next_overlay_id++,
        .type = fios_overlay->type,
        .order = fios_overlay->order,
        .process_id = fios_overlay->process_id,
        .dst = standardize_path(fios_overlay->dst),
        .src = standardize_path(fios_overlay->src)
    };

    // lower order first and in case of equality, last one inserted first
    size_t overlay_index = 0;
    while (overlay_index < overlays.size() && overlays[overlay_index].order < overlay.order)
        overlay_index++;
    auto res = overlay.id;
    overlays.insert(overlays.begin() + overlay_index, std::move(overlay));
    return res;
}

SceUID create_overlay_locked(IOState &io, SceFiosProcessOverlay *fios_overlay) {
    auto &next_id = io.global_fios_overlays ? io.global_fios_overlays->next_overlay_id : io.next_overlay_id;
    return create_overlay_in_list_locked(io.overlays, next_id, fios_overlay);
}

SceUID create_overlay(IOState &io, SceFiosProcessOverlay *fios_overlay) {
    if (io.global_fios_overlays) {
        std::scoped_lock lock(io.overlay_mutex, io.global_fios_overlays->mutex);
        return create_overlay_locked(io, fios_overlay);
    }
    std::lock_guard<std::mutex> lock(io.overlay_mutex);
    return create_overlay_locked(io, fios_overlay);
}

SceUID create_global_overlay_locked(FiosOverlayStore &store, SceFiosProcessOverlay *fios_overlay) {
    return create_overlay_in_list_locked(store.overlays, store.next_overlay_id, fios_overlay);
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
        const auto additional_savedata_mount = io.virtual_pfs_mounts.find({ vfs::MountType::SaveData, "savedata1:" });
        if (additional_savedata_mount != io.virtual_pfs_mounts.end() && path.starts_with("savedata1:"))
            return { additional_savedata_mount->second + std::string(path.substr(10)) };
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
                const bool addcont_inspected = pfsmgr::has_databases(vita_fs_path / "ux0" / "addcont" / io.addcont / entitlement, protected_addcont);
                bool has_readdcont_entitlement = false;
                if (const auto readdcont_directory = find_repatch_directory(vita_fs_path, "reAddcont", io.title_id)) {
                    const auto readdcont_entitlement = readdcont_directory->second / entitlement;
                    std::error_code ec;
                    has_readdcont_entitlement = fs::is_directory(readdcont_entitlement, ec) && !ec;
                }
                if ((!addcont_inspected || protected_addcont) && !has_readdcont_entitlement)
                    return { "PD000000000000d0:" };
            }
        }
    }
    const auto standardized_input = standardize_path(input);
    const bool application_path = standardized_input.starts_with("app0:");
    auto application_relative_path = application_path ? standardized_input.substr(5) : std::string{};
    while (!application_relative_path.empty() && application_relative_path.front() == '/')
        application_relative_path.erase(0, 1);
    if (!for_write && application_relative_path == "eboot.bin") {
        const auto game_patch = io.virtual_pfs_mounts.find(vfs::application_game_data_patch_key);
        if (game_patch != io.virtual_pfs_mounts.end()) {
            const auto patch_path = game_patch->second + "/eboot.bin";
            if (game_data_path_is_tracked(io, patch_path))
                return { resolve_mount(patch_path) };
        }
    }

    std::vector<FiosOverlay> overlays;
    if (io.global_fios_overlays) {
        std::scoped_lock lock(io.overlay_mutex, io.global_fios_overlays->mutex);
        overlays = io.global_fios_overlays->overlays;
        overlays.insert(overlays.end(), io.overlays.begin(), io.overlays.end());
    } else {
        const std::lock_guard lock(io.overlay_mutex);
        overlays = io.overlays;
    }
    std::stable_sort(overlays.begin(), overlays.end(), [](const FiosOverlay &left, const FiosOverlay &right) { return left.order < right.order; });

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

    const auto resolve_from = [&](auto &&self, std::string curr_path, size_t overlay_idx) -> std::vector<std::string> {
        while (apply_overlays && overlay_idx < overlays.size()) {
            if (is_appmeta_path(curr_path))
                break;
            const FiosOverlay &overlay = overlays[overlay_idx++];
            if (overlay.dst == overlay.src)
                continue;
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
            if (curr_path.starts_with("app0:")) {
                const auto relative_path = curr_path.substr(5);
                const auto base_path = game_base->second + relative_path;
                if (!for_write && game_patch != io.virtual_pfs_mounts.end()) {
                    const auto patch_path = game_patch->second + relative_path;
                    if (game_data_path_is_tracked(io, patch_path)) {
                        if (for_directory && game_data_path_is_tracked(io, base_path))
                            return { resolve_mount(patch_path), resolve_mount(base_path) };
                        return { resolve_mount(patch_path) };
                    }
                }
                if (for_write || game_data_path_is_tracked(io, base_path))
                    curr_path = base_path;
            } else if (game_patch != io.virtual_pfs_mounts.end()) {
                const auto patch_prefix = "ux0:/patch/" + io.title_id + "/";
                if (curr_path.starts_with(patch_prefix)) {
                    const auto patch_path = game_patch->second + "/" + curr_path.substr(patch_prefix.size());
                    if (for_write || game_data_path_is_tracked(io, patch_path))
                        curr_path = patch_path;
                }
            }
        }
        return { resolve_mount(std::move(curr_path)) };
    };

    return resolve_from(resolve_from, standardized_input, 0);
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
        return RET_ERROR(SCE_FIOS_ERROR_BAD_RESOLVE_TYPE);
    std::string path;
    const int error = copy_guest_file_path(mem, input, path, export_name);
    if (error < 0)
        return RET_ERROR(error);
    const std::string resolved = resolve_path(io, path.c_str(), vita_fs_path, mode == 1, min_order, max_order, apply_overlays);
    if (resolved.size() >= output_size)
        return RET_ERROR(SCE_FIOS_ERROR_PATH_TOO_LONG);
    if (!output || !write_guest_memory_padded(mem, output.address(), resolved.c_str(), static_cast<uint32_t>(resolved.size() + 1), output_size)) {
        LOG_ERROR("{}: invalid guest overlay output", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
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
    const bool cri_movie = std::string_view(lease.file->get_vita_loc()) == "app0:/movie/OpMovie.usm";
    if (cri_movie)
        LOG_TRACE_ONCE("CRI movie async read submitted: fd {}, request {} bytes", log_hex(fd), size);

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
        auto event = SimpleEventRef::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid);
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
                                              event, data, size, result, cookie, fd, cri_movie, pin = std::move(pin)]() mutable {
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
                if (cri_movie)
                    LOG_TRACE_ONCE("CRI movie async read completed: fd {}, result {}", log_hex(fd), read_result);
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
        auto event = SimpleEventRef::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsyncEvent", 0, thread_id, *pid);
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

// A NULL data stands for a buffer that isn't mapped
int write_file(SceUID fd, const void *data, const SceSize size, IOState &io, const char *export_name) {
    if (fd < 0) {
        LOG_WARN("Error writing fd: {}, size: {}", log_hex(fd), size);
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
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
            if (size == 0)
                return 0;
            if (!data)
                return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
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
        return IO_ERROR(not_a_file(io, fd));
    if (!host_is_directory(file->get_system_location().parent_path())) {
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
        LOG_TRACE_IF(log_file_op, "{}: Writing protected savedata file '{}' via fd: {}, size: {}", export_name,
            fs_utils::path_to_utf8(file->get_savedata_relative_path()), log_hex(fd), size);
        return written;
    }

    if (!file->is_regular_file() || !(file->get_open_mode() & SCE_O_WRONLY))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (size && !data)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    const std::lock_guard write_lock(io.write_mutex);
    // A file made read only after the open refuses the writes from then on
    if (file->read_only)
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (file->get_open_mode() & SCE_O_APPEND) {
        // An APPEND write goes to the end of the file and leaves the position where it was
        const SceOff pos = file->tell();
        file->seek(0, SCE_SEEK_END);
        const SceSSize written = write_and_flush(*file, data, size, export_name);
        file->seek(pos, SCE_SEEK_SET);
        LOG_TRACE_IF(log_file_op, "{}: Appending to fd: {}, size: {}", export_name, log_hex(fd), size);
        return static_cast<int>(written);
    }
    const SceSSize written = write_and_flush(*file, data, size, export_name);
    LOG_TRACE_IF(log_file_op, "{}: Writing to fd: {}, size: {}", export_name, log_hex(fd), size);
    return static_cast<int>(written);
}

int truncate_file(const SceUID fd, unsigned long long length, IOState &io, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);

    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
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
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    const std::lock_guard write_lock(io.write_mutex);
    if (file->read_only)
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    auto trunc = file->truncate(length);
    LOG_TRACE_IF(log_file_op, "{}: Truncating fd: {}, to size: {}", export_name, log_hex(fd), length);
    return trunc;
}

// A seek needs an open file, a directory gives EBADF whatever the whence, then whence and the new position are checked
SceOff seek_file(const SceUID fd, const SceOff offset, const SceIoSeekMode whence, IOState &io, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (!(whence == SCE_SEEK_SET || whence == SCE_SEEK_CUR || whence == SCE_SEEK_END))
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (!file->seek(offset, whence))
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);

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
    const auto std_file = find_file(io, fd);

    if (!std_file) {
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    }

    std::lock_guard lock(std_file->mutex);
    if (std_file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    return std_file->tell();
}

// The file of a pread or pwrite, or the error for a directory or a descriptor without that access
static std::shared_ptr<FileStats> positioned_file(IOState &io, SceUID fd, int access, SceSSize &error, const char *export_name) {
    {
        const std::lock_guard<std::mutex> lock(io.fd_mutex);
        if (io.dir_entries.contains(fd)) {
            error = IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
            return nullptr;
        }
    }
    auto file = find_file(io, fd);
    if (!file)
        error = IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    else if (!(file->get_open_mode() & access)) {
        error = IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        file = nullptr;
    }
    return file;
}

// Reads at an offset under the file's lock, and the file position stays where it was. A NULL data
// stands for a buffer that isn't mapped.
SceSSize pread_file(IOState &io, SceUID fd, void *data, SceSize size, SceOff offset, const char *export_name) {
    SceSSize error = 0;
    const auto file = positioned_file(io, fd, SCE_O_RDONLY, error, export_name);
    if (!file)
        return error;
    if (size && !data)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    if (offset < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    const SceOff pos = file->tell();
    if (!file->seek(offset, SCE_SEEK_SET))
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    const SceOff read = file->read(data, 1, size);
    file->seek(pos, SCE_SEEK_SET);
    LOG_TRACE_IF(log_file_op && log_file_read, "{}: Reading {} bytes of fd {} at {}", export_name, read, log_hex(fd), log_hex(offset));
    return static_cast<SceSSize>(read);
}

// Writes at an offset under the file's lock, also on an APPEND descriptor, and the file position
// stays where it was. A NULL data stands for a buffer that isn't mapped.
SceSSize pwrite_file(IOState &io, SceUID fd, const void *data, SceSize size, SceOff offset, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    SceSSize error = 0;
    const auto file = positioned_file(io, fd, SCE_O_WRONLY, error, export_name);
    if (!file)
        return error;
    if (size && !data)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    if (offset < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (file->is_protected_savedata_file()) {
        if (!size)
            return 0;
        uint64_t end_offset = 0;
        return write_protected_savedata_file(io, file->get_savedata_access(), file->get_savedata_relative_path(),
            static_cast<uint64_t>(offset), std::span(static_cast<const uint8_t *>(data), static_cast<size_t>(size)), false, end_offset);
    }
    const std::lock_guard write_lock(io.write_mutex);
    if (file->read_only)
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    const SceOff pos = file->tell();
    if (!file->seek(offset, SCE_SEEK_SET))
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    const SceSSize written = write_and_flush(*file, data, size, export_name);
    file->seek(pos, SCE_SEEK_SET);
    LOG_TRACE_IF(log_file_op, "{}: Writing to fd: {}, size: {}, at {}", export_name, log_hex(fd), size, log_hex(offset));
    return written;
}

// The host pointer an io call gets for a guest buffer: null when the buffer isn't all mapped, so the
// call gives its own error, the guest memory when one run of host memory holds it, else copy, which
// the caller moves to or from the guest so the call still runs once
static uint8_t *host_buffer(const MemState &mem, Address buf, SceSize size, std::vector<uint8_t> &copy) {
    if (!is_valid_addr_len(mem, buf, size))
        return nullptr;
    if (host_run_len(mem, buf, size) == size)
        return Ptr<uint8_t>(buf).get(mem);
    copy.resize(size);
    return copy.data();
}

int read_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name) {
    std::vector<uint8_t> copy;
    // A buffer the app may not write counts as not mapped
    uint8_t *const data = is_writable_addr_len(mem, buf, size) ? host_buffer(mem, buf, size, copy) : nullptr;
    const int result = read_file(data, io, fd, size, export_name);
    if (!copy.empty() && result > 0 && !copy_to_guest(mem, buf, copy.data(), static_cast<uint32_t>(result)))
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

int write_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name) {
    std::vector<uint8_t> copy;
    const uint8_t *const data = host_buffer(mem, buf, size, copy);
    if (!copy.empty())
        copy_from_guest(mem, copy.data(), buf, size);
    return write_file(fd, data, size, io, export_name);
}

SceSSize pread_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, SceOff offset, const char *export_name) {
    std::vector<uint8_t> copy;
    // A buffer the app may not write counts as not mapped
    uint8_t *const data = is_writable_addr_len(mem, buf, size) ? host_buffer(mem, buf, size, copy) : nullptr;
    const SceSSize result = pread_file(io, fd, data, size, offset, export_name);
    if (!copy.empty() && result > 0 && !copy_to_guest(mem, buf, copy.data(), static_cast<uint32_t>(result)))
        return IO_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

SceSSize pwrite_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, SceOff offset, const char *export_name) {
    std::vector<uint8_t> copy;
    const uint8_t *const data = host_buffer(mem, buf, size, copy);
    if (!copy.empty())
        copy_from_guest(mem, copy.data(), buf, size);
    return pwrite_file(io, fd, data, size, offset, export_name);
}

int ioctl_check(IOState &io, SceUID fd, int cmd, const char *export_name) {
    {
        const std::lock_guard<std::mutex> lock(io.fd_mutex);
        if (!io.dir_entries.contains(fd) && !io.std_files.contains(fd) && !io.tty_files.contains(fd))
            return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    }
    // Commands with these bits are internal or for system programs only
    if ((cmd & 0xE00) && cmd != SCE_IO_IOCTL_CLEAR_INTERNAL) {
        LOG_WARN("{}: ioctl command {:#x} on fd {} refused (internal/system-only flags)", export_name, cmd, fd);
        return IO_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    }
    if (cmd >= 0x8000)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    return 0;
}

int ioctl_file(IOState &io, SceUID fd, int cmd, const void *in, void *out, SceSize out_size, const char *export_name) {
    if (const int error = ioctl_check(io, fd, cmd, export_name); error < 0)
        return error;
    bool is_dir;
    {
        const std::lock_guard<std::mutex> lock(io.fd_mutex);
        is_dir = io.dir_entries.contains(fd);
    }
    switch (cmd) {
    case SCE_IO_IOCTL_CLEAR_INTERNAL:
        // The host-backed VFS does not track Vita's internal-file attribute.
        return 0;
    case SCE_IO_IOCTL_SET_BUFFER_CACHE: {
        // The settings have word 6 clear
        const SceUInt32 *const words = static_cast<const SceUInt32 *>(in);
        if (!words || words[6] != 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (is_dir)
            return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
        // The host files have no buffer cache to change
        return 0;
    }
    case SCE_IO_IOCTL_GET_BUFFER_CACHE: {
        // The answer needs word 6 clear before the directory check and 0x20 bytes after it
        SceUInt32 *const words = static_cast<SceUInt32 *>(out);
        if (!words || out_size < 0x1C || words[6] != 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (is_dir)
            return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
        if (out_size < 0x20)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        // The buffer cache of a file on ux0:
        constexpr std::array<SceUInt32, 6> cache = { 0x2000, 0x200, 2, 0x8000, 0, 0 };
        std::ranges::copy(cache, words);
        return 0;
    }
    default:
        LOG_WARN("{}: ioctl command {:#x} on fd {} refused", export_name, cmd, fd);
        return SCE_ERROR_ERRNO_EUNSUP;
    }
}

// The ioctl reads its input and output from the guest after the descriptor and command checks
int ioctl_guest(IOState &io, const MemState &mem, SceUID fd, int cmd, Address indata, SceSize inlen, Address outdata, SceSize outlen, const char *export_name) {
    if (const int error = ioctl_check(io, fd, cmd, export_name); error < 0)
        return error;
    if (cmd == SCE_IO_IOCTL_CLEAR_INTERNAL)
        return ioctl_file(io, fd, cmd, nullptr, nullptr, outlen, export_name);
    if ((indata && !is_valid_addr_len(mem, indata, inlen)) || (outdata && !is_writable_addr_len(mem, outdata, outlen)))
        return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);
    // The buffer cache settings take 0x1C bytes, an input or output shorter than that and not mapped counts as none.
    // They are copied, so a buffer over pages with separate host memory is read and written right.
    std::array<SceUInt32, 7> in{}, out{};
    const bool has_in = indata && copy_from_guest(mem, in.data(), indata, sizeof(in));
    const bool has_out = outdata && copy_from_guest(mem, out.data(), outdata, sizeof(out));
    const int result = ioctl_file(io, fd, cmd, has_in ? in.data() : nullptr, has_out ? out.data() : nullptr, outlen, export_name);
    if (has_out && result >= 0)
        copy_to_guest(mem, outdata, out.data(), sizeof(out));
    return result;
}

int devctl_guest(const MemState &mem, const fs::path &vita_fs_path, Address dev_name, SceInt cmd, Address indata, SceSize inlen, Address outdata, SceSize outlen, const char *export_name) {
    // The device name is copied with a limit of 0x400 bytes
    std::array<char, 0x400> name;
    if (dev_name) {
        const int length = strncpy_from_guest(mem, name.data(), dev_name, name.size());
        if (length < 0)
            return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);
        if (length == static_cast<int>(name.size()))
            return RET_ERROR(SCE_IO_ERROR_NO_MEMORY);
    }
    const char *const dev = dev_name ? name.data() : nullptr;
    // Commands with these bits are for system programs
    if (cmd & 0xE00)
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    if (indata && !is_valid_addr_len(mem, indata, inlen))
        return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);
    if (!dev)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    // Only the root of a device takes commands
    const VitaIoDevice device = device::get_device(dev);
    if (device == VitaIoDevice::_INVALID || !device::remove_device_from_path(dev, device).empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
    switch (cmd) {
    case SCE_IO_DEVCTL_GET_MAX_FILE_SIZE: {
        if (inlen != 0 || outlen != sizeof(uint64_t))
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (!outdata || !is_writable_addr_len(mem, outdata, outlen))
            return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);

        constexpr uint64_t max_file_size = 0xFFFFFFFFull;
        if (!copy_to_guest(mem, outdata, &max_file_size, sizeof(max_file_size)))
            return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);
        return 0;
    }
    case SCE_IO_DEVCTL_GET_FREE_SPACE: {
        // The short answer ends before the volume fields
        if (outlen != offsetof(SceIoDevInfo, serial) && outlen != sizeof(SceIoDevInfo))
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

        // A device with no host directory has no volume to report on
        std::error_code error;
        const fs::space_info space = fs::space(vita_fs_path / device::get_device_string(device, false), error);
        if (error)
            return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
        // The devices are host directories with no cluster size, so the answer uses a fixed one that
        // the sizes are rounded to
        constexpr SceSize cluster_size = 4096;
        // The answer is built in a buffer filled with 0xFF, which is copied whole
        SceIoDevInfo info;
        std::memset(&info, 0xFF, sizeof(info));
        info.max_size = space.capacity / cluster_size * cluster_size;
        info.free_size = space.available / cluster_size * cluster_size;
        info.cluster_size = cluster_size;
        if (outlen == sizeof(SceIoDevInfo)) {
            info.unused = 0;
            info.serial = 0;
            std::ranges::fill(info.label, ' ');
            info.end = 0;
        }
        if (outdata) {
            if (!is_writable_addr_len(mem, outdata, outlen))
                return RET_ERROR(SCE_IO_ERROR_INVALID_MEMORY_ACCESS);
            copy_to_guest(mem, outdata, &info, outlen);
        }
        return 0;
    }
    default:
        // The free space query is the only command a game can use
        LOG_WARN("{}: devctl command {:#x} on {} refused", export_name, cmd, dev);
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    }
}

// Fills statp from the host entry at file_path with the permissions of its guest path, false when the host stat fails
static bool stat_host_entry(const IOState &io, const fs::path &file_path, const char *guest_path, SceIoStat *statp) {
    std::uint64_t last_access_time_ticks;
    std::uint64_t creation_time_ticks;
    std::uint64_t last_modification_time_ticks;

#ifdef _WIN32
    struct _stati64 sb;
    if (_wstati64(file_path.generic_wstring().c_str(), &sb) < 0)
        return false;
    const bool host_read_only = !(sb.st_mode & _S_IWRITE);
#else
    struct stat64 sb;
    if (stat64(file_path.generic_string().c_str(), &sb) < 0)
        return false;
    const bool host_read_only = !(sb.st_mode & S_IWUSR);
#endif

    last_access_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_atime) * VITA_CLOCKS_PER_SEC;
    creation_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_ctime) * VITA_CLOCKS_PER_SEC;
    last_modification_time_ticks = RTC_OFFSET + static_cast<uint64_t>(sb.st_mtime) * VITA_CLOCKS_PER_SEC;

#ifndef _WIN32
#undef st_atime
#undef st_mtime
#undef st_ctime
#endif

    // The attributes are left 0
    statp->st_mode = entry_permissions(io, guest_path, host_read_only);
    std::error_code type_error;
    if (fs::is_regular_file(file_path, type_error)) {
        statp->st_size = sb.st_size;
        statp->st_mode |= SCE_S_IFREG;
    }
    if (host_is_directory(file_path)) {
        statp->st_size = IO_DIRECTORY_SIZE;
        statp->st_mode |= SCE_S_IFDIR;
    }

    __RtcTicksToPspTime(&statp->st_atime, last_access_time_ticks);
    __RtcTicksToPspTime(&statp->st_mtime, last_modification_time_ticks);
    __RtcTicksToPspTime(&statp->st_ctime, creation_time_ticks);

    return true;
}

// Finds the host entry a guest path names, or gives the error of the lookup. clean_file gets the
// checked guest path.
static int find_host_entry(IOState &io, const char *file, const fs::path &vita_fs_path, std::string &clean_file, fs::path &file_path, std::string *mounted_path = nullptr) {
    // A null path is refused by the lookup
    if (!file)
        return SCE_ERROR_ERRNO_EFAULT;
    const char *trimmed = lookup_path_start(file);
    file = skip_dot_names(trimmed);
    if (const int error = check_path_names(file, clean_file); error != 0)
        return error;
    // With "./" in front, app0:'s root gives ENODEV, though ux0:'s is found
    if (file != trimmed && clean_file == "app0:/")
        return SCE_ERROR_ERRNO_ENODEV;
    file = clean_file.c_str();
    if (is_appmeta_path(file)) {
        file_path = appmeta_host_path(io, file);
        if (file_path.empty())
            return SCE_ERROR_ERRNO_ENOENT;
        if (mounted_path)
            *mounted_path = file;
        return 0;
    }
    auto device = device::get_device(file);
    const auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", file);
        return unknown_device_error(file);
    }

    const auto resolved_path = resolve_path(io, file, vita_fs_path);
    if (is_appmeta_path(resolved_path)) {
        file_path = appmeta_host_path(io, resolved_path.c_str());
        if (file_path.empty())
            return SCE_ERROR_ERRNO_ENOENT;
        if (mounted_path)
            *mounted_path = resolved_path;
        return 0;
    }
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    if (translated_path.empty() || ((device == VitaIoDevice::savedata0 || device == VitaIoDevice::savedata1) && io.device_paths.savedata0.empty()))
        return SCE_ERROR_ERRNO_ENOENT;
    file_path = find_host_path(io, device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio));

    // A name the host can't hold isn't found
    std::error_code exists_error;
    if (!fs::exists(file_path, exists_error)) {
        // A file used as a directory gives ENOTDIR once the case-insensitive lookup misses too
        const int missing_error = goes_through_file(file_path) ? SCE_ERROR_ERRNO_ENOTDIR : SCE_ERROR_ERRNO_ENOENT;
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
                    return missing_error;
                }
            }
        } else {
            LOG_ERROR("Missing file at {} (target path: {})", file_path, file);
            return missing_error;
        }
    }
    return 0;
}

int stat_file(IOState &io, const char *file, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name, const SceUID fd) {
    const std::string relative_path = file ? resolve_trophy_relative_path(io, file) : std::string{};
    if (file)
        file = relative_path.c_str();
    const std::lock_guard savedata_lock(io.savedata_mutex);
    assert(statp != nullptr);

    memset(statp, '\0', sizeof(SceIoStat));

    fs::path file_path = "";
    const char *guest_path = nullptr;
    // Keeps the entry of a descriptor, and so its guest path, alive until the stat is done
    std::shared_ptr<VitaStats> fd_entry;
    // Holds the checked path, which the guest path below points into
    std::string clean_file;
    std::string mounted_path;
    if (fd == invalid_fd) {
        if (const int error = find_host_entry(io, file, vita_fs_path, clean_file, file_path, &mounted_path); error != 0)
            return IO_ERROR(error);
        file = clean_file.c_str();
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting file: {} ({})", export_name, file, file_path);
        guest_path = file;
    } else if (const auto fd_dir = find_dir(io, fd)) {
        file_path = fd_dir->get_system_location();
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting dir fd: {}", export_name, log_hex(fd));
        fd_entry = fd_dir;
        guest_path = fd_dir->get_vita_loc();
    } else { // We have previously opened and defined the location
        const auto fd_file = find_file(io, fd);
        if (!fd_file)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADF);

        std::lock_guard lock(fd_file->mutex);
        if (fd_file->closed)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
        if (is_appmeta_path(fd_file->get_vita_loc())) {
            file_path = appmeta_host_path(io, fd_file->get_vita_loc());
            if (file_path.empty())
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            mounted_path = fd_file->get_vita_loc();
        } else {
            file_path = fd_file->get_system_location();
        }
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting fd: {}", export_name, log_hex(fd));
        fd_entry = fd_file;
        guest_path = fd_file->get_vita_loc();
    }

    if (!stat_host_entry(io, file_path, guest_path, statp))
        return IO_ERROR_UNK();
    if ((statp->st_mode & SCE_S_IFREG) && !mounted_path.empty()) {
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
    return 0;
}

int stat_file_by_fd(IOState &io, const SceUID fd, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name) {
    assert(statp != nullptr);
    memset(statp, '\0', sizeof(SceIoStat));

    if (fd == invalid_fd)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);

    return stat_file(io, nullptr, statp, vita_fs_path, export_name, fd);
}

// Tells if a date can be stored, the month length and the microseconds aren't checked
static bool is_valid_date(const SceDateTime &date) {
    return date.year >= IO_DATE_YEAR_MIN && date.year <= IO_DATE_YEAR_MAX && date.month >= 1 && date.month <= IO_DATE_MONTH_MAX
        && date.day >= 1 && date.day <= IO_DATE_DAY_MAX && date.hour <= IO_DATE_HOUR_MAX && date.minute <= IO_DATE_MINUTE_MAX
        && date.second <= IO_DATE_SECOND_MAX;
}

// Gives EINVAL for a chstat whose dates or mode can't be stored
static int check_stat_change(const IOState &io, const SceIoStat &stat, const int bits) {
    if ((bits & SCE_CST_CT) && !is_valid_date(stat.st_ctime))
        return SCE_ERROR_ERRNO_EINVAL;
    if ((bits & SCE_CST_MT) && !is_valid_date(stat.st_mtime))
        return SCE_ERROR_ERRNO_EINVAL;
    if ((bits & SCE_CST_AT) && !is_valid_date(stat.st_atime))
        return SCE_ERROR_ERRNO_EINVAL;
    if ((bits & SCE_CST_MODE) && !entry_read_only(io, stat.st_mode))
        return SCE_ERROR_ERRNO_EINVAL;
    return 0;
}

// Sets the modification time and the mode of a chstat, Vita3K doesn't store the creation and access times
static int apply_stat_change(IOState &io, const fs::path &host_path, const SceIoStat &stat, const int bits) {
    if (bits & SCE_CST_MT) {
        const auto seconds = static_cast<std::time_t>((__RtcPspTimeToTicks(&stat.st_mtime) - RTC_OFFSET) / VITA_CLOCKS_PER_SEC);
        std::error_code error;
        fs::last_write_time(host_path, fs_utils::from_time_t(seconds), error);
        if (error)
            return host_open_error(error.default_error_condition().value());
    }
    if (bits & SCE_CST_MODE)
        return set_read_only_with_open_files(io, host_path, *entry_read_only(io, stat.st_mode));
    return 0;
}

// Gives ENOSPC when a size change grows the file past the free space, the size counts as unsigned
static int check_size_space(const fs::path &host_path, const SceOff size) {
    const auto new_size = static_cast<std::uintmax_t>(size);
    std::error_code error;
    const std::uintmax_t old_size = fs::file_size(host_path, error);
    if (error || new_size <= old_size)
        return 0;
    const fs::space_info space = fs::space(host_path.parent_path(), error);
    return !error && new_size - old_size > space.available ? SCE_ERROR_ERRNO_ENOSPC : 0;
}

int change_stat(IOState &io, const char *path, const SceIoStat *stat, const int bits, const fs::path &vita_fs_path, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    path = skip_dot_names(skip_spaces(path));
    std::string clean_path;
    if (const int error = check_path_names(path, clean_path); error != 0)
        return IO_ERROR(error);
    path = clean_path.c_str();
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    const std::string resolved_path = resolve_path(io, path, vita_fs_path, true);
    fs::path protected_relative;
    std::shared_ptr<SavedataAccess> protected_access;
    if (protected_pfs_relative_path(io, resolved_path, protected_relative, protected_access)) {
        if (!stat)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (const int error = check_stat_change(io, *stat, bits); error != 0)
            return IO_ERROR(error);
        if ((bits & SCE_CST_SIZE) && stat->st_size < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (bits & ~SCE_CST_SIZE) {
            LOG_ERROR("{}: metadata changes on protected savedata are not supported", export_name);
            return IO_ERROR(SCE_ERROR_ERRNO_EUNSUP);
        }
        return (bits & SCE_CST_SIZE) ? truncate_protected_savedata_file(io, protected_access, protected_relative, stat->st_size) : 0;
    }
    if (is_appmeta_path(resolved_path)) {
        LOG_ERROR("{}: metadata changes on mounted PFS paths are not supported", export_name);
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    }
    auto device = device::get_device(path);
    const auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(path));
    device = device::get_device(resolved_path);
    const auto translated_path = translate_path(resolved_path.c_str(), device, io.device_paths);
    auto host_path = find_host_path(io, device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio));
    if (overlaps_savedata_mount(io, host_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    std::error_code exists_error;
    if (!fs::exists(host_path, exists_error) && io.case_isens_find_enabled) {
        if (auto other_case = find_other_case(io, device_for_icase, translated_path, host_path); !other_case.empty())
            host_path = std::move(other_case);
    }
    if (!fs::exists(host_path, exists_error))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

    if (is_read_only_mount(device::get_device(resolved_guest_path(path))) || (!io.can_modify_device_root() && is_read_only_root(path)))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (bits & SCE_CST_SIZE) {
        if (host_is_directory(host_path))
            return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
        if (const int error = check_write_access(host_path); error != 0)
            return IO_ERROR(error);
    }
    if (!stat)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (const int error = check_stat_change(io, *stat, bits); error != 0)
        return IO_ERROR(error);

    LOG_TRACE_IF(log_file_op, "{}: Changing the stat of {} ({}), bits: {}", export_name, path, host_path, log_hex(bits));
    if (bits & SCE_CST_SIZE) {
        const std::lock_guard write_lock(io.write_mutex);
        // Checked again under the lock, so a mode change can't land between the check and the resize
        if (const int error = check_write_access(host_path); error != 0)
            return IO_ERROR(error);
        if (const int error = check_size_space(host_path, stat->st_size); error != 0)
            return IO_ERROR(error);
        std::error_code error;
        fs::resize_file(host_path, stat->st_size, error);
        if (error)
            return IO_ERROR(host_open_error(error.default_error_condition().value()));
    }
    if (const int error = apply_stat_change(io, host_path, *stat, bits); error != 0)
        return IO_ERROR(error);
    return 0;
}

int change_stat_by_fd(IOState &io, const SceUID fd, const SceIoStat *stat, const int bits, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(not_a_file(io, fd));
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (file->is_protected_savedata_file()) {
        if (!stat)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (const int error = check_stat_change(io, *stat, bits); error != 0)
            return IO_ERROR(error);
        if ((bits & SCE_CST_SIZE) && stat->st_size < 0)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (bits & ~SCE_CST_SIZE) {
            LOG_ERROR("{}: metadata changes on protected savedata are not supported", export_name);
            return IO_ERROR(SCE_ERROR_ERRNO_EUNSUP);
        }
        if ((bits & SCE_CST_SIZE) && !file->can_write_file())
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        return (bits & SCE_CST_SIZE) ? truncate_protected_savedata_file(io, file->get_savedata_access(), file->get_savedata_relative_path(), stat->st_size) : 0;
    }
    if (!file->get_file_pointer())
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    const fs::path &host_path = file->get_system_location();
    if (is_read_only_mount(device::get_device(resolved_guest_path(file->get_vita_loc()))))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (bits & SCE_CST_SIZE) {
        if (!(file->get_open_mode() & SCE_O_WRONLY))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        if (const int error = check_write_access(host_path); error != 0)
            return IO_ERROR(error);
    }
    if (!stat)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (const int error = check_stat_change(io, *stat, bits); error != 0)
        return IO_ERROR(error);

    LOG_TRACE_IF(log_file_op, "{}: Changing the stat of fd: {}, bits: {}", export_name, log_hex(fd), log_hex(bits));
    if (bits & SCE_CST_SIZE) {
        const std::lock_guard write_lock(io.write_mutex);
        if (file->read_only)
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        if (const int error = check_size_space(host_path, stat->st_size); error != 0)
            return IO_ERROR(error);
        if (file->truncate(stat->st_size) != 0)
            return IO_ERROR(host_open_error(errno));
    }
    if (const int error = apply_stat_change(io, host_path, *stat, bits); error != 0)
        return IO_ERROR(error);
    return 0;
}

int change_stat_guest(IOState &io, MemState &mem, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits, const fs::path &vita_fs_path, const char *export_name) {
    SceIoStat value{};
    if (!stat || !read_guest_memory(mem, stat.address(), &value, sizeof(value))) {
        LOG_ERROR("{}: invalid guest stat input at {}", export_name, log_hex(stat.address()));
        return stat ? SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS : SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    std::string name;
    const int error = copy_guest_file_path(mem, path, name, export_name);
    return error < 0 ? error : change_stat(io, name.c_str(), &value, bits, vita_fs_path, export_name);
}

int change_stat_by_fd_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const SceIoStat> stat, int bits, const char *export_name) {
    SceIoStat value{};
    if (!stat || !read_guest_memory(mem, stat.address(), &value, sizeof(value))) {
        LOG_ERROR("{}: invalid guest stat input at {}", export_name, log_hex(stat.address()));
        return stat ? SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS : SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return change_stat_by_fd(io, fd, &value, bits, export_name);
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
    return with_guest_io_path(mem, path, export_name, [&](const char *name) {
        const int result = create_dir(io, name, mode, vita_fs_path, export_name);
        static std::atomic_flag reported_shell_mkdir_mode = ATOMIC_FLAG_INIT;
        static std::atomic_flag reported_shell_mkdir_access = ATOMIC_FLAG_INIT;
        const std::string_view guest_path(name);
        if (io.app_path == "vs0:vsh/shell" && (guest_path.starts_with("ur0:temp") || guest_path.starts_with("ur0:/temp"))) {
            if (result == SCE_ERROR_ERRNO_EINVAL && !reported_shell_mkdir_mode.test_and_set())
                LOG_WARN("Shell temporary mkdir rejected: path='{}', mode={}, error={}", name, log_hex(mode), log_hex(result));
            else if (result == SCE_ERROR_ERRNO_EACCES && !reported_shell_mkdir_access.test_and_set())
                LOG_WARN("Shell temporary mkdir denied: path='{}', mode={}, error={}", name, log_hex(mode), log_hex(result));
        }
        return result;
    });
}

int remove_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name) {
    return with_guest_io_path(mem, path, export_name, [&](const char *name) { return remove_dir(io, name, vita_fs_path, export_name); });
}

// The first file open to write past descriptor fd whose host file is host_path, or any file on the
// device when host_path is its root. fd gets each descriptor looked at.
static std::shared_ptr<FileStats> next_file_to_sync(const IOState &io, SceUID &fd, const fs::path &host_path, const bool device_root) {
    std::lock_guard lock(io.fd_mutex);
    for (auto entry = io.std_files.upper_bound(fd); entry != io.std_files.end(); ++entry) {
        fd = entry->first;
        const fs::path &location = entry->second->get_system_location();
        std::error_code ignored;
        const bool on_path = device_root
            ? std::mismatch(host_path.begin(), host_path.end(), location.begin(), location.end()).first == host_path.end()
            : fs::equivalent(location, host_path, ignored);
        if (on_path && entry->second->can_write_file())
            return entry->second;
    }
    return nullptr;
}

int sync_path(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    std::string clean_path;
    fs::path host_path;
    if (const int error = find_host_entry(io, path, vita_fs_path, clean_path, host_path); error != 0)
        return IO_ERROR(error);
    LOG_TRACE_IF(log_file_op, "{}: Syncing path: {} ({})", export_name, clean_path, host_path);
    // A device root syncs every file open on the device and a failed one doesn't fail the call.
    // Another path syncs the files open on it, so a directory has nothing to flush.
    const bool device_root = device::remove_device_from_path(clean_path, device::get_device(clean_path)).empty();
    // A root's host path can end in a separator, which would be an empty name to match
    const fs::path match_path = host_path.has_filename() ? host_path : host_path.parent_path();
    SceUID fd = std::numeric_limits<SceUID>::min();
    while (const std::shared_ptr<FileStats> file = next_file_to_sync(io, fd, match_path, device_root)) {
        std::lock_guard lock(file->mutex);
        if (file->closed || file->sync(0) == 0)
            continue;
        if (!device_root)
            return IO_ERROR(host_open_error(errno));
        LOG_ERROR("{}: Failed to sync fd {} on {}: host errno {}", export_name, log_hex(fd), clean_path, errno);
    }
    return 0;
}

int close_file(IOState &io, const SceUID fd, const char *export_name) {
    LOG_TRACE_IF(log_file_op, "{}: Closing file fd: {}", export_name, log_hex(fd));

    StdFiles::node_type file;
    bool tty = false;
    {
        std::lock_guard lock(io.fd_mutex);
        tty = io.tty_files.erase(fd) != 0;
        file = io.std_files.extract(fd);
    }
    if (file.empty() && !tty)
        return IO_ERROR(not_a_file(io, fd));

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
    // A null path is refused by the lookup
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    file = skip_dot_names(skip_spaces(file));
    std::string clean_file;
    if (const int error = check_path_names(file, clean_file); error != 0)
        return IO_ERROR(error);
    file = clean_file.c_str();
    const std::string relative_path = resolve_trophy_relative_path(io, file);
    file = relative_path.c_str();
    if (std::string_view(file).starts_with("trophy_sys0:")) {
        const auto host_path = appmeta_host_path(io, file);
        if (host_path.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

        const auto mounted_file = game_data_layer(io, file, host_path);
        if (!mounted_file || (mounted_file->layer && mounted_file->layer->mode() != pfsmgr::Mode::Mode20))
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
    if (is_app_data_mount(io, file)) {
        const auto host = appmeta_host_path(io, file);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        const auto mounted_file = game_data_layer(io, file, host);
        if (!mounted_file || mounted_file->layer)
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

        std::error_code error_code;
        if (!fs::exists(host, error_code)) {
            if (error_code) {
                LOG_ERROR("Cannot inspect mounted file '{}': {}", file, error_code.message());
                return IO_ERROR(SCE_ERROR_ERRNO_EIO);
            }
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        if (fs::is_directory(host, error_code))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (error_code) {
            LOG_ERROR("Cannot inspect mounted file '{}': {}", file, error_code.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }

        if (!fs::remove(host, error_code)) {
            if (!error_code)
                return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
            LOG_ERROR("Cannot remove mounted app data file '{}': {}", file, error_code.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        if (error_code) {
            LOG_ERROR("Cannot remove mounted app data file '{}': {}", file, error_code.message());
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        return 0;
    }
    if (is_appmeta_path(file))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto device = device::get_device(file);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", file);
        return IO_ERROR(unknown_device_error(file));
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
    // The parent is checked before the name is looked up
    if (const int error = check_parent_access(io, file, emulated_path); error != 0)
        return IO_ERROR(error);
    if (host_is_directory(emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
    if (!host_exists(emulated_path)) {
        LOG_ERROR("File does not exist at path: {} (target path: {})", emulated_path, file);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    LOG_TRACE_IF(log_file_op, "{}: Removing file {} ({})", export_name, file, device::construct_normalized_path(device, translated_path));

    std::error_code error_code{};
    const auto res = remove_entry(emulated_path, error_code);

    if (!res || error_code.value()) {
        LOG_ERROR("Cannot remove file: {} ({})", file, device::construct_normalized_path(device, translated_path));
        LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

int rename(IOState &io, const char *old_name, const char *new_name, const fs::path &vita_fs_path, const char *export_name) {
    // A null path is refused by the lookup
    if (!old_name)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    old_name = skip_dot_names(skip_spaces(old_name));
    std::string clean_old_name;
    if (const int error = check_path_names(old_name, clean_old_name); error != 0)
        return IO_ERROR(error);
    old_name = clean_old_name.c_str();
    // A null path is refused by the lookup
    if (!new_name)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    new_name = skip_dot_names(skip_spaces(new_name));
    std::string clean_new_name;
    if (const int error = check_path_names(new_name, clean_new_name); error != 0)
        return IO_ERROR(error);
    new_name = clean_new_name.c_str();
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
        return IO_ERROR(unknown_device_error(old_name));
    }

    auto new_device = device::get_device(new_name);
    if (new_device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", new_name);
        return IO_ERROR(unknown_device_error(new_name));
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

    // Each parent is checked before the name in it is looked up
    const auto emulated_old_path = device::construct_emulated_path(old_device, translated_old_path, vita_fs_path, io.redirect_stdio);
    if (overlaps_savedata_mount(io, emulated_old_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    if (const int error = check_parent_access(io, old_name, emulated_old_path); error != 0)
        return IO_ERROR(error);
    if (!host_exists(emulated_old_path)) {
        LOG_ERROR("File does not exist at path: {} (target path: {})", emulated_old_path, old_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto emulated_new_path = device::construct_emulated_path(new_device, translated_new_path, vita_fs_path, io.redirect_stdio);
    if (const int error = check_parent_access(io, new_name, emulated_new_path); error != 0)
        return IO_ERROR(error);
    // A rename never replaces an entry, the source itself included
    std::error_code exists_error;
    if (fs::exists(emulated_new_path, exists_error))
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
    if (exists_error)
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    if (overlaps_savedata_mount(io, emulated_new_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

    LOG_TRACE_IF(log_file_op, "{}: Renaming file {} to {} ({} to {})", export_name, old_name, new_name, emulated_old_path, emulated_new_path);

    // A host directory needs write access to move into another parent, so a read only one gets it for the move
    std::error_code type_error;
    const bool read_only_dir = fs::symlink_status(emulated_old_path, type_error).type() == fs::file_type::directory && is_read_only(emulated_old_path);
    if (read_only_dir) {
        if (const int error = set_read_only(emulated_old_path, false); error != 0)
            return IO_ERROR(error);
    }
    const std::error_code error_code = rename_no_replace(emulated_old_path, emulated_new_path);
    if (read_only_dir)
        set_read_only(error_code ? emulated_old_path : emulated_new_path, true);
    if (error_code == std::errc::file_exists)
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
    if (error_code == std::errc::permission_denied)
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    if (error_code) {
        LOG_ERROR("Cannot rename file: {} to {} ({} to {})", old_name, new_name, emulated_old_path, emulated_new_path);
        LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

int prepare_dir_path(IOState &io, const char *path, std::string &clean_path, const char *export_name) {
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    path = skip_dot_names(skip_spaces(path));
    const std::string relative_path = resolve_trophy_relative_path(io, path);
    path = relative_path.c_str();
    if (const int error = check_path_names(path, clean_path); error != 0)
        return IO_ERROR(error);
    path = clean_path.c_str();
    if (!is_appmeta_path(path) && device::get_device(path) == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(path));
    return 0;
}

SceUID open_resolved_dir_locked(IOState &io, const char *path, const std::vector<std::string> &candidates, const fs::path &vita_fs_path, const char *export_name) {
    std::vector<DirPtr> opened;
    std::vector<std::string> opened_vita_paths;
    fs::path dir_path;
    std::string mounted_path;
    std::shared_ptr<void> mount_lease;
    for (const auto &candidate : candidates) {
        std::vector<fs::path> host_paths;
        if (is_appmeta_path(candidate)) {
            std::lock_guard lock(io.appmeta_mutex);
            const auto mount = io.mounts.get_directory(mounted_path_key(io, candidate));
            if (mount) {
                mount_lease = mount->lease;
                mounted_path = candidate;
            }
        }
        if (is_appmeta_path(candidate)) {
            host_paths = appmeta_host_paths(io, candidate.c_str());
        } else {
            const auto unresolved = expand_unresolved_path(io, candidate.c_str(), vita_fs_path);
            if (!unresolved.empty()) {
                auto host_path = find_host_path(io, unresolved);
                if (!fs::exists(host_path) && io.case_isens_find_enabled) {
                    auto device = device::get_device(candidate);
                    const auto translated_path = translate_path(candidate.c_str(), device, io.device_paths);
                    if (device != VitaIoDevice::_INVALID && !translated_path.empty()) {
                        const bool found = find_case_isens_path(io, device, translated_path, host_path);
                        host_path = find_in_cache(io, string_utils::tolower(host_path.string()));
                        if (!found || host_path.empty())
                            continue;
                    }
                }
                host_paths.push_back(std::move(host_path));
            }
        }
        for (const auto &candidate_path : host_paths) {
            if (!fs::exists(candidate_path))
                continue;
            if (!fs::is_directory(candidate_path)) {
                if (opened.empty()) {
                    LOG_ERROR("Not a directory: {} (target path: {})", candidate_path, path);
                    return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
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
            opened_vita_paths.push_back(candidate);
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
    auto dir = std::make_shared<DirStats>(mounted_path.empty() ? path : mounted_path.c_str(), normalized, dir_path, std::move(opened), std::move(opened_vita_paths));
    dir->hold_mount(std::move(mount_lease));
    SceUID fd;
    {
        std::lock_guard lock(io.fd_mutex);
        fd = io.next_fd++;
        io.dir_entries.emplace(fd, std::move(dir));
    }

    LOG_TRACE_IF(log_file_op, "{}: Opening dir {} ({}), fd: {}", export_name, path, normalized, log_hex(fd));

    return fd;
}

SceUID open_dir(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name) {
    std::string clean_path;
    if (const int error = prepare_dir_path(io, path, clean_path, export_name); error != 0)
        return error;
    const std::lock_guard savedata_lock(io.savedata_mutex);
    const auto candidates = is_appmeta_path(clean_path) ? std::vector<std::string>{ clean_path } : resolve_overlay_paths(io, clean_path.c_str(), vita_fs_path, false, 0, 0xFF, true);
    return open_resolved_dir_locked(io, clean_path.c_str(), candidates, vita_fs_path, export_name);
}

SceUID read_dir(IOState &io, const SceUID fd, SceIoDirent *dent, const fs::path &vita_fs_path, const char *export_name) {
    const std::lock_guard savedata_lock(io.savedata_mutex);
    std::shared_ptr<DirStats> dir;
    {
        std::lock_guard lock(io.fd_mutex);
        const auto entry = io.dir_entries.find(fd);
        if (entry != io.dir_entries.end())
            dir = entry->second;
    }
    if (!dir || !dir->is_directory())
        return IO_ERROR(not_a_dir(io, fd));
    if (!dent)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);

    // The whole entry is cleared, also at the end of the listing
    memset(dent, '\0', sizeof(*dent));

    while (true) {
        std::string name;
        std::string entry_path;
        {
            std::lock_guard lock(dir->mutex);
            do {
                const auto entry = dir->get_dir_ptr();
                if (!entry)
                    return 0;
                entry_path = dir->get_current_vita_loc();
                name = get_file_in_dir(entry);
            } while (name == "." || name == ".." || !dir->add_entry(string_utils::tolower(name)));
        }
        auto file_path = std::move(entry_path);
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

bool copy_path(const fs::path &src_path, const fs::path &vita_fs_path, const std::string &app_title_id, const std::string &app_category) {
    // Check if is path
    if (app_category.contains("gp")) {
        const auto app_path{ vita_fs_path / "ux0/app" / app_title_id };
        const auto result = fs_utils::copy_directory_contents(src_path, app_path);

        fs::remove_all(src_path);

        return result;
    }

    return true;
}

int create_dir(IOState &io, const char *dir, int mode, const fs::path &vita_fs_path, const char *export_name, const bool recursive) {
    // The mode is checked before anything else
    if (!recursive && !is_valid_create_mode(mode))
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    // A null path is refused by the lookup
    if (!dir)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    dir = skip_dot_names(skip_spaces(dir));
    std::string clean_dir;
    if (const int error = check_path_names(dir, clean_dir); error != 0)
        return IO_ERROR(error);
    dir = clean_dir.c_str();
    const std::string relative_path = resolve_trophy_relative_path(io, dir);
    dir = relative_path.c_str();
    fs::path protected_relative;
    std::shared_ptr<SavedataAccess> protected_access;
    if (protected_pfs_relative_path(io, dir, protected_relative, protected_access)) {
        const auto host = appmeta_host_path(io, dir, true);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (fs::exists(host)) {
            if (fs::is_directory(host))
                return recursive ? 0 : SCE_ERROR_ERRNO_EEXIST;
            return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        }
        if (!recursive && !fs::exists(host.parent_path()))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        return mutate_protected_pfs(io, protected_access, [&](pfsmgr::PfsSession &session) {
            session.create_directories(protected_relative);
        });
    }
    if (is_app_data_mount(io, dir)) {
        const auto host = appmeta_host_path(io, dir, false, true);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        const auto mounted_path = game_data_layer(io, dir, host);
        if (!mounted_path || (mounted_path->layer && mounted_path->layer->mode() != pfsmgr::Mode::Mode20))
            return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);

        if (host_exists(host)) {
            if (host_is_directory(host))
                return recursive ? 0 : SCE_ERROR_ERRNO_EEXIST;
            return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        }
        if (!host_exists(host.parent_path()))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        const auto read_only = entry_read_only(io, mode);
        if (!recursive && !read_only)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);

        std::error_code error;
        const bool created = recursive ? fs::create_directories(host, error) : fs::create_directory(host, error);
        if (error) {
            if (error == std::errc::file_exists && host_is_directory(host))
                return SCE_ERROR_ERRNO_EEXIST;
            return IO_ERROR(host_open_error(error.default_error_condition().value()));
        }
        if (!created && !recursive)
            return host_is_directory(host) ? SCE_ERROR_ERRNO_EEXIST : IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        if (!recursive && *read_only) {
            if (const int mode_error = set_read_only(host, true); mode_error != 0)
                return IO_ERROR(mode_error);
        }
        LOG_TRACE_IF(log_file_op, "{}: Creating mounted AppData dir {} ({})", export_name, dir, host);
        return 0;
    }
    if (is_appmeta_path(dir))
        return IO_ERROR(SCE_ERROR_ERRNO_EBADFD);
    auto device = device::get_device(dir);
    if (device == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(dir));
    const auto resolved_path = resolve_path(io, dir, vita_fs_path, true);
    if (protected_pfs_relative_path(io, resolved_path, protected_relative, protected_access)) {
        const auto host = appmeta_host_path(io, resolved_path.c_str(), true);
        if (host.empty())
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        if (fs::exists(host)) {
            if (fs::is_directory(host))
                return recursive ? 0 : SCE_ERROR_ERRNO_EEXIST;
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
    if (recursive) {
        // The directories are made only on a mount that can be written
        if (is_read_only_mount(device::get_device(resolved_guest_path(dir))))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        std::error_code error;
        fs::create_directories(emulated_path, error);
        if (error)
            return IO_ERROR(host_open_error(error.default_error_condition().value()));
        return 0;
    }

    auto parent_path = emulated_path.parent_path();
    if (!emulated_path.has_filename())
        parent_path = parent_path.parent_path();
    if (goes_through_file(emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
    if (!host_exists(parent_path)) // Vita cannot recursively create directories
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    // The parent and the mode are checked before the name is looked up
    if (const int error = check_parent_access(io, dir, emulated_path); error != 0)
        return IO_ERROR(error);
    const auto read_only = entry_read_only(io, mode);
    if (!read_only)
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (host_exists(emulated_path)) {
        if (host_is_directory(emulated_path))
            return SCE_ERROR_ERRNO_EEXIST;
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
    }

    LOG_TRACE_IF(log_file_op, "{}: Creating new dir {} ({})", export_name, dir, device::construct_normalized_path(device, translated_path));

    std::error_code create_error;
    if (!fs::create_directory(emulated_path, create_error)) {
        LOG_ERROR("Failed to create directory at {} (target path: {}): {}", emulated_path, dir, create_error.message());
        return IO_ERROR(create_error ? host_open_error(create_error.default_error_condition().value()) : SCE_ERROR_ERRNO_ENOENT);
    }
    if (*read_only) {
        if (const int error = set_read_only(emulated_path, true); error != 0)
            return IO_ERROR(error);
    }

    return 0;
}

int close_dir(IOState &io, const SceUID fd, const char *export_name) {
    DirEntries::node_type dir;
    {
        std::lock_guard lock(io.fd_mutex);
        dir = io.dir_entries.extract(fd);
    }

    LOG_TRACE_IF(log_file_op, "{}: Closing dir fd: {}", export_name, log_hex(fd));

    if (dir.empty())
        return IO_ERROR(not_a_dir(io, fd));

    return 0;
}

int remove_dir(IOState &io, const char *dir, const fs::path &vita_fs_path, const char *export_name, const bool recursive) {
    // A null path is refused by the lookup
    if (!dir)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    dir = skip_dot_names(skip_spaces(dir));
    std::string clean_dir;
    if (const int error = check_path_names(dir, clean_dir); error != 0)
        return IO_ERROR(error);
    dir = clean_dir.c_str();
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
        return IO_ERROR(unknown_device_error(dir));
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

    // The save data remove calls pass a file or a directory, and remove it with what it holds
    if (recursive) {
        // The tree is removed only from a mount that can be written
        if (is_read_only_mount(device::get_device(resolved_guest_path(dir))))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        std::error_code error;
        const auto removed = fs_utils::remove_tree(emulated_path, error);
        if (error) {
            LOG_ERROR("Cannot remove dir: {} ({}): {}", dir, device::construct_normalized_path(device, translated_path), error.message());
            return IO_ERROR(host_open_error(error.default_error_condition().value()));
        }
        if (removed == 0)
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        return 0;
    }

    // The parent is checked before the name is looked up
    if (const int error = check_parent_access(io, dir, emulated_path); error != 0)
        return IO_ERROR(error);
    // The Vita removes only a directory, and only an empty one
    std::error_code error_code;
    if (fs::exists(emulated_path, error_code)) {
        if (!fs::is_directory(emulated_path, error_code))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
        if (!fs::is_empty(emulated_path, error_code))
            return IO_ERROR(SCE_ERROR_ERRNO_ENOTEMPTY);
    }
    if (!remove_entry(emulated_path, error_code)) {
        // An entry added after the check
        if (error_code == std::errc::directory_not_empty)
            return IO_ERROR(SCE_ERROR_ERRNO_ENOTEMPTY);
        LOG_ERROR("Cannot remove dir: {} ({})", dir, device::construct_normalized_path(device, translated_path));
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

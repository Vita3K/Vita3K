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

#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <rtc/rtc.h>
#include <util/log.h>
#include <util/preprocessor.h>
#include <util/string_utils.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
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

#define IO_ERROR(retval) io_error_impl(retval, export_name, __func__)
#define IO_ERROR_UNK() IO_ERROR(-1)

// Path inside the app image when the translated path is in the app being run from an image
static std::optional<std::string> get_app_image_path(const IOState &io, const VitaIoDevice device, const std::string &translated_path) {
    if (!io.app_image || ((device != VitaIoDevice::ux0) && (device != VitaIoDevice::gro0)))
        return std::nullopt;

    // Dot names are resolved first, so that no other spelling of a path gets past the image
    std::vector<std::string_view> names;
    for (size_t start = 0; start <= translated_path.size();) {
        const size_t end = std::min(translated_path.find_first_of("/\\", start), translated_path.size());
        const auto name = std::string_view(translated_path).substr(start, end - start);
        if (name == "..") {
            if (names.empty())
                return std::nullopt;
            names.pop_back();
        } else if (!name.empty() && name != ".") {
            names.push_back(name);
        }
        start = end + 1;
    }
    std::string clean_path;
    for (const auto name : names) {
        if (!clean_path.empty())
            clean_path += '/';
        clean_path += name;
    }

    // The names of ux0: match in any letter case, as the names inside the image do
    const auto same_letter = [](const char a, const char b) {
        const auto lower = [](const char c) { return ((c >= 'A') && (c <= 'Z')) ? static_cast<char>(c - 'A' + 'a') : c; };
        return lower(a) == lower(b);
    };
    const auto &root = io.device_paths.app0;
    if (root.empty() || (clean_path.size() < root.size()) || !std::equal(root.begin(), root.end(), clean_path.begin(), same_letter))
        return std::nullopt;
    if (clean_path.size() == root.size())
        return std::string{};
    if (clean_path[root.size()] != '/')
        return std::nullopt;

    return clean_path.substr(root.size() + 1);
}

// The error of a path that names nothing in the app image: ENOTDIR when it goes through a file
static int app_image_missing_error(const AppImage &image, std::string_view image_path) {
    for (auto slash = image_path.find_last_of('/'); slash != std::string_view::npos; slash = image_path.find_last_of('/')) {
        image_path = image_path.substr(0, slash);
        if (const auto parent = image.stat(image_path))
            return parent->is_directory ? SCE_ERROR_ERRNO_ENOENT : SCE_ERROR_ERRNO_ENOTDIR;
    }
    return SCE_ERROR_ERRNO_ENOENT;
}

constexpr bool log_file_op = true;
constexpr bool log_file_read = false;
constexpr bool log_file_seek = false;
constexpr bool log_file_stat = false;

namespace vfs {

bool read_file(const VitaIoDevice device, FileBuffer &buf, const fs::path &vita_fs_path, const fs::path &vfs_file_path) {
    const auto host_file_path = device::construct_emulated_path(device, vfs_file_path, vita_fs_path);
    return fs_utils::read_data(host_file_path, buf);
}

bool read_file(const IOState &io, const VitaIoDevice device, FileBuffer &buf, const fs::path &vita_fs_path, const fs::path &vfs_file_path) {
    if (const auto image_path = get_app_image_path(io, device, vfs_file_path.generic_string()))
        return io.app_image->read_file(*image_path, buf);

    return read_file(device, buf, vita_fs_path, vfs_file_path);
}

bool is_app_image_path(const IOState &io, const VitaIoDevice device, const fs::path &vfs_file_path) {
    return get_app_image_path(io, device, vfs_file_path.generic_string()).has_value();
}

bool read_app_file(FileBuffer &buf, const fs::path &vita_fs_path, const std::string &app_path, const fs::path &vfs_file_path) {
    return read_file(VitaIoDevice::ux0, buf, vita_fs_path, fs::path("app") / app_path / vfs_file_path);
}

bool read_app_file(FileBuffer &buf, const IOState &io, const fs::path &vita_fs_path, const fs::path &vfs_file_path) {
    if (io.app_image)
        return io.app_image->read_file(vfs_file_path.generic_string(), buf);

    return read_app_file(buf, vita_fs_path, io.app_path, vfs_file_path);
}

bool app_file_exists(const IOState &io, const fs::path &vita_fs_path, const fs::path &vfs_file_path) {
    if (io.app_image)
        return io.app_image->stat(vfs_file_path.generic_string()).has_value();

    return fs::exists(vita_fs_path / "ux0/app" / io.app_path / vfs_file_path);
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

bool AppImage::read_file(const std::string_view path, std::vector<uint8_t> &buf) const {
    // What is read whole is a module at most
    constexpr uint64_t max_size = 1ULL << 30;
    const auto file = open(path);
    if (!file || (file->size() > max_size))
        return false;

    buf.resize(file->size());
    return file->read(0, buf.data(), buf.size()) == buf.size();
}

fs::path AppImage::extract_file(const std::string_view path, const fs::path &cache_dir) const {
    const auto file = open(path);
    if (!file || cache_dir.empty())
        return {};

    // The copy never leaves cache_dir
    const auto relative_path = fs_utils::utf8_to_path(std::string(path));
    if (relative_path.empty() || relative_path.has_root_path() || (std::find(relative_path.begin(), relative_path.end(), "..") != relative_path.end()))
        return {};

    // One thread at a time writes a file, and the directory is this process's alone
    static std::mutex extract_mutex;
    const std::lock_guard lock(extract_mutex);
    const auto dst = cache_dir / relative_path;
    std::error_code ec;
    if (fs::is_regular_file(dst, ec) && (fs::file_size(dst, ec) == file->size()))
        return dst;

    fs::create_directories(dst.parent_path(), ec);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    std::vector<char> chunk(1 << 20);
    for (uint64_t offset = 0; offset < file->size(); offset += chunk.size()) {
        const auto read = file->read(offset, chunk.data(), chunk.size());
        out.write(chunk.data(), read);
        if (read == 0)
            break;
    }
    out.close();
    if (!out || (fs::file_size(dst, ec) != file->size())) {
        fs::remove(dst, ec);
        return {};
    }

    return dst;
}

// ****************************
// * End utility functions *
// ****************************

static bool is_valid_output_path(const VitaIoDevice device) {
    return !(device == VitaIoDevice::savedata0 || device == VitaIoDevice::savedata1 || device == VitaIoDevice::app0
        || device == VitaIoDevice::_INVALID || device == VitaIoDevice::addcont0 || device == VitaIoDevice::cache0 || device == VitaIoDevice::tty0
        || device == VitaIoDevice::tty1 || device == VitaIoDevice::tty2 || device == VitaIoDevice::tty3
        || device == VitaIoDevice::music0 || device == VitaIoDevice::photo0 || device == VitaIoDevice::video0);
}

bool init(IOState &io, const fs::path &cache_path, const fs::path &log_path, const fs::path &vita_fs_path, bool redirect_stdio) {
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
    fs::create_directories(ux0 / "app");
    fs::create_directories(ux0 / "music");
    fs::create_directories(ux0 / "picture");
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
    {
        std::lock_guard lock(io.fd_mutex);
        io.std_files.clear();
        io.dir_entries.clear();
        io.tty_files.clear();
        io.next_fd = 1;
    }

    io.device_paths = {};
    io.addcont.clear();
    io.content_id.clear();
    io.savedata.clear();
    io.title_id.clear();
    io.app_path.clear();
    io.app_image.reset();
    io.app_image_cache_path.clear();
    io.app_image_cache_owner.reset();

    io.cachemap.clear();

    {
        std::lock_guard<std::mutex> lock(io.overlay_mutex);
        io.overlays.clear();
        io.next_overlay_id = 1;
    }
}

void init_device_paths(IOState &io) {
    io.device_paths.savedata0 = "user/" + io.user_id + "/savedata/" + io.savedata;
    io.device_paths.app0 = "app/" + io.app_path;
    io.device_paths.addcont0 = "addcont/" + io.addcont;
    io.device_paths.cache0.clear();
}

bool init_savedata_app_path(IOState &io, const fs::path &vita_fs_path) {
    const fs::path user_id_path{ vita_fs_path / "ux0" / "user" / io.user_id };
    const fs::path savedata_path{ user_id_path / "savedata" };
    const fs::path savedata_game_path{ savedata_path / io.savedata };

    fs::create_directories(user_id_path);
    fs::create_directories(savedata_path);
    fs::create_directories(savedata_game_path);

    // The user directories the AppMgr mounts hand out
    const fs::path ur0_user_id_path{ vita_fs_path / "ur0" / "user" / io.user_id };
    fs::create_directories(ur0_user_id_path / "psnfriend");
    fs::create_directories(ur0_user_id_path / "psnmsg");
    fs::create_directories(ur0_user_id_path / "near");

    return true;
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
    case VitaIoDevice::savedata1: {
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.savedata0);
        device = VitaIoDevice::ux0;
        break;
    }
    case VitaIoDevice::app0: { // Redirect app0: to ux0:app/<title_id>
        relative_path = device::remove_device_from_path(relative_path, device, device_paths.app0);
        device = VitaIoDevice::ux0;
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

fs::path expand_path(IOState &io, const char *path, const fs::path &vita_fs_path) {
    auto device = device::get_device(path);

    const auto translated_path = translate_path(path, device, io.device_paths);
    // No host path when the file can't be extracted, the path in ux0:app is not this app
    if (const auto image_path = get_app_image_path(io, device, translated_path))
        return io.app_image->extract_file(*image_path, io.app_image_cache_path);

    return device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio).string();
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
constexpr int IO_PATH_NAMES_MAX = 10;
constexpr int IO_PATH_NAMES_HELD = 16;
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

// Tells if a create or chstat mode makes a read only entry at the caller's access level,
// or returns no value if the mode is invalid.
static std::optional<bool> entry_read_only(const IOState &io, const int mode) {
    if (!io.system_io) {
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
    if (is_read_only_mount(device) || (io.game_level && has_read_only_root(device) && path_depth(path) <= 1))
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
    if (io.system_io && host_read_only)
        return IO_MODE_MOUNT_READ_ONLY;
    if (is_read_only_mount(device::get_device(resolved_guest_path(path))))
        return IO_MODE_MOUNT_READ_ONLY;
    if (is_read_only_root(path) || host_read_only)
        return IO_MODE_READ_ONLY;
    return IO_MODE_WRITABLE;
}

SceUID open_file(IOState &io, const char *path, const int flags, const SceMode mode, const fs::path &vita_fs_path, const char *export_name) {
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    const char *trimmed = lookup_path_start(path);
    path = skip_dot_names(trimmed);
    const bool prefixed = path != trimmed;
    std::string clean_path;
    if (const int error = check_path_names(path, clean_path); error != 0)
        return IO_ERROR(error);
    // A device root isn't a file. On firmware 3.65 opening ux0:'s gives ENODEV, and app0:'s gives
    // ENOENT, or ENODEV with "./" in front.
    if (clean_path == "ux0:/" || (prefixed && clean_path == "app0:/"))
        return IO_ERROR(SCE_ERROR_ERRNO_ENODEV);
    if (clean_path == "app0:/")
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    path = clean_path.c_str();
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

    const auto translated_path = translate_path(path, device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    if (const auto image_path = get_app_image_path(io, device, translated_path)) {
        // The checks of a host file in the same order, in a parent that can't be written
        const auto image_stat = io.app_image->stat(*image_path);
        const int missing_error = image_stat ? 0 : app_image_missing_error(*io.app_image, *image_path);
        if (missing_error == SCE_ERROR_ERRNO_ENOTDIR)
            return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
        if (image_stat && image_stat->is_directory)
            return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
        if (image_stat && ((flags & (SCE_O_CREAT | SCE_O_EXCL)) == (SCE_O_CREAT | SCE_O_EXCL)))
            return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);
        if ((flags & (SCE_O_APPEND | SCE_O_TRUNC)) == (SCE_O_APPEND | SCE_O_TRUNC))
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (!image_stat) {
            // A create is refused by the parent, when there is one
            const auto slash = image_path->find_last_of('/');
            const auto parent = (slash == std::string::npos) ? std::string_view{} : std::string_view(*image_path).substr(0, slash);
            if ((flags & SCE_O_CREAT) && io.app_image->stat(parent))
                return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
            LOG_ERROR("Missing file {} in the app image (target path: {})", *image_path, path);
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        if ((flags & (SCE_O_CREAT | SCE_O_TRUNC)) == (SCE_O_CREAT | SCE_O_TRUNC))
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        if (open_access_refused(flags))
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        if (flags & SCE_O_WRONLY) {
            LOG_ERROR("Cannot open {} for writing, the app runs from a read-only image", path);
            return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
        }
        auto image_file = io.app_image->open(*image_path);
        if (!image_file) {
            LOG_ERROR("Failed to open {} in the app image (target path: {})", *image_path, path);
            return IO_ERROR(SCE_ERROR_ERRNO_EIO);
        }

        const auto normalized_path = device::construct_normalized_path(device, translated_path);
        auto file = std::make_shared<FileStats>(path, normalized_path, std::move(image_file));
        file->read_only = true;
        SceUID fd;
        {
            std::lock_guard lock(io.fd_mutex);
            fd = io.next_fd++;
            io.std_files.emplace(fd, std::move(file));
        }

        LOG_TRACE_IF(log_file_op, "{}: Opening file {} ({}), fd: {}", export_name, path, normalized_path, log_hex(fd));
        return fd;
    }

    auto system_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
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
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);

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
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
        const auto read_only = entry_read_only(io, mode);
        if (!is_valid_create_mode(mode) || !read_only)
            return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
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
        return IO_ERROR(SCE_ERROR_ERRNO_EINVAL);
    // A write open of a read only entry is refused, and a new read only file stays when this refuses it
    if ((flags & SCE_O_WRONLY) && (is_read_only(system_path) || is_read_only_mount(device::get_device(resolved_guest_path(path)))))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    const auto normalized_path = device::construct_normalized_path(device, translated_path);

    auto stream = create_file(system_path, flags);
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
    if (std::fflush(file.get_file_pointer()) != 0)
        return IO_ERROR(host_open_error(errno));
    return static_cast<SceSSize>(written);
}

// A NULL data stands for a buffer that isn't mapped
int write_file(SceUID fd, const void *data, const SceSize size, const IOState &io, const char *export_name) {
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
                if (s.back() == '\n')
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

    if (file->get_image_file())
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    if (!host_is_directory(file->get_system_location().parent_path())) {
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT); // TODO: Is it the right error code?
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

int truncate_file(const SceUID fd, unsigned long long length, const IOState &io, const char *export_name) {
    if (fd < 0)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);

    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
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
    if (!copy.empty() && result > 0)
        copy_to_guest(mem, buf, copy.data(), result);
    return result;
}

int write_guest_buffer(const IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name) {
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
    if (!copy.empty() && result > 0)
        copy_to_guest(mem, buf, copy.data(), static_cast<uint32_t>(result));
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
    if ((cmd & 0xE00) && cmd != SCE_IO_IOCTL_CLEAR_INTERNAL)
        return IO_ERROR(SCE_ERROR_ERRNO_EUNSUP);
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

// Fills statp for an entry of the app image, which has no dates
static void fill_app_image_stat(const IOState &io, const char *guest_path, const AppImageStat &image_stat, SceIoStat *statp) {
    statp->st_mode = entry_permissions(io, guest_path, true);
    if (image_stat.is_directory) {
        statp->st_size = IO_DIRECTORY_SIZE;
        statp->st_mode |= SCE_S_IFDIR;
    } else {
        statp->st_size = image_stat.size;
        statp->st_mode |= SCE_S_IFREG;
    }

    __RtcTicksToPspTime(&statp->st_atime, RTC_OFFSET);
    __RtcTicksToPspTime(&statp->st_mtime, RTC_OFFSET);
    __RtcTicksToPspTime(&statp->st_ctime, RTC_OFFSET);
}

// Finds the host entry a guest path names, or gives the error of the lookup. clean_file gets the
// checked guest path. A path inside the app image is given in image_path instead, when asked for.
static int find_host_entry(IOState &io, const char *file, const fs::path &vita_fs_path, std::string &clean_file, fs::path &file_path, std::optional<std::string> *image_path = nullptr) {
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
    auto device = device::get_device(file);
    auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", file);
        return unknown_device_error(file);
    }

    const auto translated_path = translate_path(file, device, io.device_paths);
    if (image_path) {
        *image_path = get_app_image_path(io, device, translated_path);
        if (*image_path)
            return 0;
    }
    file_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);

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
    assert(statp != nullptr);

    memset(statp, '\0', sizeof(SceIoStat));

    fs::path file_path = "";
    const char *guest_path = nullptr;
    // Keeps the entry of a descriptor, and so its guest path, alive until the stat is done
    std::shared_ptr<VitaStats> fd_entry;
    // Holds the checked path, which the guest path below points into
    std::string clean_file;
    if (fd == invalid_fd) {
        std::optional<std::string> image_path;
        if (const int error = find_host_entry(io, file, vita_fs_path, clean_file, file_path, &image_path); error != 0)
            return IO_ERROR(error);
        file = clean_file.c_str();
        if (image_path) {
            const auto image_stat = io.app_image->stat(*image_path);
            if (!image_stat) {
                LOG_ERROR("Missing file {} in the app image (target path: {})", *image_path, file);
                return IO_ERROR(app_image_missing_error(*io.app_image, *image_path));
            }
            fill_app_image_stat(io, file, *image_stat, statp);
            return 0;
        }
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting file: {} ({})", export_name, file, file_path);
        guest_path = file;
    } else if (const auto fd_dir = find_dir(io, fd)) {
        if (fd_dir->is_from_image()) {
            fill_app_image_stat(io, fd_dir->get_vita_loc(), { .is_directory = true, .size = 0 }, statp);
            return 0;
        }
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
        if (const auto image_file = fd_file->get_image_file()) {
            fill_app_image_stat(io, fd_file->get_vita_loc(), { .is_directory = false, .size = image_file->size() }, statp);
            return 0;
        }
        file_path = fd_file->get_system_location();
        LOG_TRACE_IF(log_file_op && log_file_stat, "{}: Statting fd: {}", export_name, log_hex(fd));
        fd_entry = fd_file;
        guest_path = fd_file->get_vita_loc();
    }

    if (!stat_host_entry(io, file_path, guest_path, statp))
        return IO_ERROR_UNK();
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
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    path = skip_dot_names(skip_spaces(path));
    std::string clean_path;
    if (const int error = check_path_names(path, clean_path); error != 0)
        return IO_ERROR(error);
    path = clean_path.c_str();
    auto device = device::get_device(path);
    const auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(path));
    const auto translated_path = translate_path(path, device, io.device_paths);
    if (const auto image_path = get_app_image_path(io, device, translated_path))
        return IO_ERROR(io.app_image->stat(*image_path) ? SCE_ERROR_ERRNO_EACCES : SCE_ERROR_ERRNO_ENOENT);
    auto host_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
    // A name the host can't hold isn't found
    std::error_code exists_error;
    if (!fs::exists(host_path, exists_error) && io.case_isens_find_enabled) {
        if (auto other_case = find_other_case(io, device_for_icase, translated_path, host_path); !other_case.empty())
            host_path = std::move(other_case);
    }
    if (!fs::exists(host_path, exists_error))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);

    if (is_read_only_mount(device::get_device(resolved_guest_path(path))) || (io.game_level && is_read_only_root(path)))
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
    const auto file = find_file(io, fd);
    if (!file)
        return IO_ERROR(not_a_file(io, fd));
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);

    const fs::path &host_path = file->get_system_location();
    if (file->get_image_file() || is_read_only_mount(device::get_device(resolved_guest_path(file->get_vita_loc()))))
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

int sync_file(IOState &io, const SceUID fd, const char *export_name) {
    const auto file = find_file(io, fd);
    if (!file)
        return find_dir(io, fd) ? 0 : IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    std::lock_guard lock(file->mutex);
    if (file->closed)
        return IO_ERROR(SCE_ERROR_ERRNO_EBADF);
    if (!(file->get_open_mode() & SCE_O_WRONLY))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);
    LOG_TRACE_IF(log_file_op, "{}: Syncing fd: {}", export_name, log_hex(fd));
    if (file->sync() != 0)
        return IO_ERROR(host_open_error(errno));
    return 0;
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
    std::string clean_path;
    fs::path host_path;
    std::optional<std::string> image_path;
    if (const int error = find_host_entry(io, path, vita_fs_path, clean_path, host_path, &image_path); error != 0)
        return IO_ERROR(error);
    // Nothing in an app image is open to write
    if (image_path)
        return io.app_image->stat(*image_path) ? 0 : IO_ERROR(app_image_missing_error(*io.app_image, *image_path));
    LOG_TRACE_IF(log_file_op, "{}: Syncing path: {} ({})", export_name, clean_path, host_path);
    // A device root syncs every file open on the device and a failed one doesn't fail the call.
    // Another path syncs the files open on it, so a directory has nothing to flush.
    const bool device_root = device::remove_device_from_path(clean_path, device::get_device(clean_path)).empty();
    // A root's host path can end in a separator, which would be an empty name to match
    const fs::path match_path = host_path.has_filename() ? host_path : host_path.parent_path();
    SceUID fd = std::numeric_limits<SceUID>::min();
    while (const std::shared_ptr<FileStats> file = next_file_to_sync(io, fd, match_path, device_root)) {
        std::lock_guard lock(file->mutex);
        if (file->closed || file->sync() == 0)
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
        if (opened_file->close() != 0) {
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
    auto device = device::get_device(file);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", file);
        return IO_ERROR(unknown_device_error(file));
    }

    const auto translated_path = translate_path(file, device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", translated_path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (get_app_image_path(io, device, translated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    const auto emulated_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
    // The parent is checked before the name is looked up
    if (const int error = check_parent_access(io, file, emulated_path); error != 0)
        return IO_ERROR(error);
    if (host_is_directory(emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EISDIR);
    if (!host_exists(emulated_path))
        LOG_ERROR("File does not exist at path: {} (target path: {})", emulated_path, file);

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

    const auto translated_old_path = translate_path(old_name, old_device, io.device_paths);
    if (translated_old_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", old_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto translated_new_path = translate_path(new_name, new_device, io.device_paths);
    if (translated_new_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", new_name);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (get_app_image_path(io, old_device, translated_old_path) || get_app_image_path(io, new_device, translated_new_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    // Each parent is checked before the name in it is looked up
    const auto emulated_old_path = device::construct_emulated_path(old_device, translated_old_path, vita_fs_path, io.redirect_stdio);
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
    if (error_code) {
        LOG_ERROR("Cannot rename file: {} to {} ({} to {})", old_name, new_name, emulated_old_path, emulated_new_path);
        LOG_ERROR("Error code: {} ({})", error_code.value(), error_code.message());
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    return 0;
}

SceUID open_dir(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name) {
    // A null path is refused by the lookup
    if (!path)
        return IO_ERROR(SCE_ERROR_ERRNO_EFAULT);
    path = skip_dot_names(skip_spaces(path));
    std::string clean_path;
    if (const int error = check_path_names(path, clean_path); error != 0)
        return IO_ERROR(error);
    path = clean_path.c_str();
    auto device = device::get_device(path);
    auto device_for_icase = device;
    if (device == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(path));
    const auto translated_path = translate_path(path, device, io.device_paths);

    if (const auto image_path = get_app_image_path(io, device, translated_path)) {
        auto entries = io.app_image->list(*image_path);
        if (!entries) {
            if (io.app_image->stat(*image_path))
                return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
            LOG_ERROR("Directory {} does not exist in the app image (target path: {})", *image_path, path);
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }

        const auto normalized = device::construct_normalized_path(device, translated_path);
        auto dir = std::make_shared<DirStats>(path, normalized, std::move(*entries));
        SceUID fd;
        {
            std::lock_guard lock(io.fd_mutex);
            fd = io.next_fd++;
            io.dir_entries.emplace(fd, std::move(dir));
        }

        LOG_TRACE_IF(log_file_op, "{}: Opening dir {} ({}), fd: {}", export_name, path, normalized, log_hex(fd));
        return fd;
    }

    const auto entry_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
    if (host_exists(entry_path) && !host_is_directory(entry_path))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
    auto dir_path = entry_path / "";
    if (!host_exists(dir_path)) {
        if (io.case_isens_find_enabled) {
            // Attempt a case-insensitive file search.
            const auto original_dir_path = dir_path;
            const auto cached_path = find_in_cache(io, string_utils::tolower(dir_path.string()));
            if (!cached_path.empty()) {
                dir_path = cached_path;
                LOG_TRACE("Found cached directory path at {}", dir_path);
            } else {
                const bool path_found = find_case_isens_path(io, device_for_icase, translated_path, dir_path);
                dir_path = find_in_cache(io, string_utils::tolower(dir_path.string().substr(0, dir_path.string().size() - 1)));
                if (!dir_path.empty() && path_found) {
                    LOG_TRACE("Found directory on case-sensitive filesystem at {}", dir_path);
                } else {
                    LOG_ERROR("Directory does not exist at {} (target path: {})", original_dir_path, path);
                    return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
                }
            }
        } else {
            LOG_ERROR("Directory does not exist at: {} (target path: {})", dir_path, path);
            return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
    }

    // A differently cased name found above can be a file
    if (!host_is_directory(dir_path))
        return IO_ERROR(SCE_ERROR_ERRNO_ENOTDIR);
    const DirPtr opened = create_shared_dir(dir_path);
    if (!opened) {
        LOG_ERROR("Failed to open directory at: {} (target path: {})", dir_path, path);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const auto normalized = device::construct_normalized_path(device, translated_path);
    auto dir = std::make_shared<DirStats>(path, normalized, dir_path, opened);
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

    std::string d_name_utf8;
    {
        std::lock_guard lock(dir->mutex);
        if (dir->is_from_image()) {
            const auto entry = dir->next_image_entry();
            if (!entry)
                return 0;
            d_name_utf8 = *entry;
        } else {
            do {
                const auto d = dir->get_dir_ptr();
                if (!d)
                    return 0;
                d_name_utf8 = get_file_in_dir(d);
            } while (d_name_utf8 == "." || d_name_utf8 == "..");
        }
    }
    dent->d_name[d_name_utf8.copy(dent->d_name, sizeof(dent->d_name) - 1)] = '\0';
    const auto file_path = std::string(dir->get_vita_loc()) + '/' + d_name_utf8;

    LOG_TRACE_IF(log_file_op, "{}: Reading entry {} of fd: {}", export_name, file_path, log_hex(fd));
    if (dir->is_from_image()) {
        auto device = device::get_device(file_path);
        const auto translated_path = translate_path(file_path.c_str(), device, io.device_paths);
        const auto image_path = get_app_image_path(io, device, translated_path);
        const auto image_stat = image_path ? io.app_image->stat(*image_path) : std::nullopt;
        if (!image_stat)
            return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);
        fill_app_image_stat(io, file_path.c_str(), *image_stat, &dent->d_stat);
        return 1;
    }
    if (!stat_host_entry(io, dir->get_system_location() / fs_utils::utf8_to_path(d_name_utf8), file_path.c_str(), &dent->d_stat))
        return IO_ERROR(SCE_ERROR_ERRNO_EMFILE);
    return 1; // move to the next file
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
    auto device = device::get_device(dir);
    if (device == VitaIoDevice::_INVALID)
        return IO_ERROR(unknown_device_error(dir));
    const auto translated_path = translate_path(dir, device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Failed to translate path: {}", dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (get_app_image_path(io, device, translated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    const auto emulated_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);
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
    if (host_exists(emulated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EEXIST);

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
    auto device = device::get_device(dir);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", dir);
        return IO_ERROR(unknown_device_error(dir));
    }

    const auto translated_path = translate_path(dir, device, io.device_paths);
    if (translated_path.empty()) {
        LOG_ERROR("Cannot translate path: {}", dir);
        return IO_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    if (get_app_image_path(io, device, translated_path))
        return IO_ERROR(SCE_ERROR_ERRNO_EACCES);

    LOG_TRACE_IF(log_file_op, "{}: Removing dir {} ({})", export_name, dir, device::construct_normalized_path(device, translated_path));

    const auto emulated_path = device::construct_emulated_path(device, translated_path, vita_fs_path, io.redirect_stdio);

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

static std::string standardize_path(std::string_view path) {
    // replace app0:... by app0:/...
    bool start_with_app0 = path.starts_with("app0:");
    if (start_with_app0 && path.size() >= 6 && path[5] != '/')
        return "app0:/" + std::string(path.substr(5));
    else
        return std::string(path);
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

    // find location where to put it
    size_t overlay_index = 0;
    // lower order first and in case of equality, last one inserted first
    while (overlay_index < io.overlays.size() && overlay.order < io.overlays[overlay_index].order)
        overlay_index++;
    auto res = overlay.id;
    io.overlays.insert(io.overlays.begin() + overlay_index, std::move(overlay));

    return res;
}

std::string resolve_path(IOState &io, const char *input, const SceUInt32 min_order, const SceUInt32 max_order) {
    std::lock_guard<std::mutex> lock(io.overlay_mutex);

    std::string curr_path = input;

    size_t overlay_idx = 0;
    while (overlay_idx < io.overlays.size() && io.overlays[overlay_idx].order < min_order)
        overlay_idx++;

    while (overlay_idx < io.overlays.size()) {
        const FiosOverlay &overlay = io.overlays[overlay_idx];
        overlay_idx++;

        if (overlay.order > max_order)
            break;

        if (!curr_path.starts_with(overlay.dst))
            continue;

        // replace dst with src
        curr_path = overlay.src + curr_path.substr(overlay.dst.size());
    }

    return curr_path;
}

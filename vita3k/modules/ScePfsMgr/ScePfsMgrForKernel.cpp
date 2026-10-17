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

#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <module/guest_string.h>
#include <module/module.h>
#include <pfsmgr/modes.h>
#include <util/tracy.h>
#include <vfs/mounts.h>

#include <array>
#include <filesystem>
#include <optional>
#include <string>

TRACY_MODULE_NAME(ScePfsMgrForKernel);

namespace {

std::optional<std::string> read_pfs_string(MemState &mem, Ptr<const char> value, uint32_t limit, const char *export_name) {
    uint32_t length = 0;
    if (!value || module::bounded_guest_string_length(mem, value.address(), limit, length) != module::GuestStringError::none || length >= limit) {
        LOG_ERROR("{}: invalid guest string", export_name);
        return std::nullopt;
    }

    std::string result(length, '\0');
    if (length && !read_guest_memory(mem, value.address(), result.data(), length)) {
        LOG_ERROR("{}: cannot read guest string", export_name);
        return std::nullopt;
    }
    return result;
}

int mount_pfs(EmuEnvState &emuenv, SceUID thread_id, const std::string &path, const std::string &name,
    Ptr<const uint8_t> key, uint32_t mode, const char *export_name) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (path.empty() || name.empty())
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    const auto source = expand_path(emuenv.io, path.c_str(), emuenv.vita_fs_path);
    if (source.empty()) {
        LOG_ERROR("{}: cannot resolve PFS source path '{}'", export_name, path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    std::error_code error;
    const auto canonical_source = std::filesystem::canonical(source, error);
    if (error) {
        LOG_ERROR("{}: cannot open PFS source path '{}': {}", export_name, source, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    if (const auto mounted = emuenv.io.mounts.get_directory(name)) {
        if (mounted->canonical_source == canonical_source)
            return SCE_KERNEL_OK;
        LOG_ERROR("{}: PFS drive '{}' is already mounted from a different path", export_name, name);
        return RET_ERROR(SCE_ERROR_ERRNO_EEXIST);
    }

    const auto scope = emuenv.kernel.is_primary_address_space(caller->cpu->mem) ? vfs::MountScope::Shell : vfs::MountScope::Application;
    bool mounted = false;
    if (mode == static_cast<uint32_t>(pfsmgr::Mode::Mode20)) {
        mounted = emuenv.io.mounts.mount_directory(name, canonical_source, {}, {}, emuenv.io.title_id,
            pfsmgr::Mode::Mode20, {}, scope);
    } else if (mode == static_cast<uint32_t>(pfsmgr::Mode::Mode5)) {
        std::optional<std::array<uint8_t, 16>> savedata_key;
        if (key) {
            savedata_key.emplace();
            if (!read_guest_memory(caller->cpu->mem, key.address(), savedata_key->data(), savedata_key->size()))
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        mounted = emuenv.io.mounts.mount_savedata_directory(name, canonical_source, savedata_key, scope);
    } else {
        const auto pfs_mode = static_cast<pfsmgr::Mode>(mode);
        if (!pfsmgr::validate_read_mode(pfs_mode)) {
            LOG_ERROR("{}: unsupported PFS mode {}", export_name, mode);
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
        }
        const auto license_directory = emuenv.vita_fs_path / "ux0" / "license" / "app" / emuenv.io.title_id;
        mounted = emuenv.io.mounts.mount_directory(name, canonical_source, {}, license_directory,
            emuenv.io.title_id, pfs_mode, {}, scope);
    }

    if (!mounted) {
        LOG_ERROR("{}: failed to mount '{}' as '{}' in mode {}", export_name, path, name, mode);
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }
    return SCE_KERNEL_OK;
}

std::optional<std::string> read_pfs_name(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> name, const char *export_name) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return std::nullopt;
    }
    auto copied_name = read_pfs_string(caller->cpu->mem, name, 32, export_name);
    if (!copied_name || copied_name->empty())
        return std::nullopt;
    return copied_name;
}

} // namespace

EXPORT(int, scePfsMount, Ptr<const char> path, Ptr<const char> name, uint64_t auth_id,
    Ptr<const uint8_t> key, uint32_t mode) {
    TRACY_FUNC(scePfsMount, path, name, auth_id, key, mode);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto copied_path = read_pfs_string(caller->cpu->mem, path, 4096, export_name);
    const auto copied_name = read_pfs_string(caller->cpu->mem, name, 32, export_name);
    if (!copied_path || !copied_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    return mount_pfs(emuenv, thread_id, *copied_path, *copied_name, key, mode, export_name);
}

EXPORT(int, scePfsMount2, Ptr<const char> path, Ptr<const char> name, Ptr<const uint8_t> key, uint32_t mode) {
    TRACY_FUNC(scePfsMount2, path, name, key, mode);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto copied_path = read_pfs_string(caller->cpu->mem, path, 4096, export_name);
    const auto copied_name = read_pfs_string(caller->cpu->mem, name, 32, export_name);
    if (!copied_path || !copied_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    return mount_pfs(emuenv, thread_id, *copied_path, *copied_name, key, mode, export_name);
}

EXPORT(int, scePfsApprove, Ptr<const char> name, uint64_t auth_id) {
    TRACY_FUNC(scePfsApprove, name, auth_id);
    const auto copied_name = read_pfs_name(emuenv, thread_id, name, export_name);
    if (!copied_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!emuenv.io.mounts.get_directory(*copied_name))
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    return SCE_KERNEL_OK;
}

EXPORT(int, scePfsDisapprove, Ptr<const char> name, uint64_t auth_id) {
    TRACY_FUNC(scePfsDisapprove, name, auth_id);
    const auto copied_name = read_pfs_name(emuenv, thread_id, name, export_name);
    if (!copied_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!emuenv.io.mounts.get_directory(*copied_name))
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    return SCE_KERNEL_OK;
}

EXPORT(int, scePfsUnmount, Ptr<const char> name) {
    TRACY_FUNC(scePfsUnmount, name);
    const auto copied_name = read_pfs_name(emuenv, thread_id, name, export_name);
    if (!copied_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!emuenv.io.mounts.unmount_directory(*copied_name))
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    return SCE_KERNEL_OK;
}

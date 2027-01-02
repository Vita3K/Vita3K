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

#include "SceFios2Kernel.h"
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <io/types.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <modules/module_parent.h>
#include <vfs/mounts.h>

#include <algorithm>
#include <array>
#include <unordered_map>

struct SceFiosKernelDH {
    SceUInt32 magic;
    SceUID pid;
    SceUID fd;
    Ptr<void> head;
    Ptr<void> tail;
    Ptr<void> next;
    char path[1024];
};

constexpr SceUInt32 fios_dh_magic = 0x6f766468;
#define FIOS_DH_MAX 64

struct FiosDirectoryState {
    std::mutex mutex;
    std::unordered_map<MemState *, std::unordered_map<Address, SceUID>> processes;
};

LIBRARY_INIT(SceFios2Kernel) {
    emuenv.kernel.obj_store.create<FiosDirectoryState>();
}

void release_fios_directory_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<FiosDirectoryState>();
    const std::lock_guard lock(state->mutex);
    state->processes.erase(&mem);
}

static bool valid_fios_directory_handle(MemState &mem, Ptr<SceFiosKernelDH> dh, SceUID pid, SceUID fd) {
    SceFiosKernelDH handle{};
    return dh && copy_from_guest(mem, &handle, dh.address(), sizeof(handle))
        && handle.magic == fios_dh_magic && handle.pid == pid && handle.fd == fd;
}
EXPORT(int, sceFiosKernelOverlayDHOpenSyncForDriver, SceUID *out_dh, const char *path, SceUInt8 min_order, SceUInt8 max_order) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!out_dh)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    std::string clean_path;
    if (const int error = prepare_dir_path(*context->io, path, clean_path, export_name); error != 0)
        return error;
    const std::lock_guard savedata_lock(context->io->savedata_mutex);
    const auto candidates = vfs::is_mount_path(clean_path) ? std::vector<std::string>{ clean_path }
                                                           : resolve_overlay_paths(*context->io, clean_path.c_str(), emuenv.vita_fs_path, false, min_order, max_order, true);
    const SceUID dh = open_resolved_dir_locked(*context->io, clean_path.c_str(), candidates, emuenv.vita_fs_path, export_name);
    if (dh < 0)
        return dh;
    *out_dh = dh;
    return 0;
}

EXPORT(int, sceFiosKernelOverlayDHReadSyncForDriver, SceUID dh, SceIoDirent *dirent) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const int result = read_dir(*context->io, dh, dirent, emuenv.vita_fs_path, export_name);
    if (result == 0)
        return static_cast<int>(SCE_FIOS_ERROR_EOF);
    return result < 0 ? result : 0;
}

EXPORT(int, sceFiosKernelOverlayDHCloseSyncForDriver, SceUID dh) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return close_dir(*context->io, dh, export_name);
}

EXPORT(int, ksceFiosKernelOverlayDHOpenSync, Ptr<Ptr<SceFiosKernelDH>> out_dh, Ptr<const char> path, SceUInt32 min_order, SceUInt32 max_order) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!out_dh || !path)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    auto &mem = context->thread->cpu->mem;
    const Ptr<SceFiosKernelDH> empty{};
    if (!is_writable_addr_len(mem, out_dh.address(), sizeof(empty))
        || !write_guest_memory(mem, out_dh.address(), &empty, sizeof(empty)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    std::array<char, 1024> host_path{};
    const int length = strncpy_from_guest(mem, host_path.data(), path.address(), static_cast<uint32_t>(host_path.size()));
    if (length < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (length == static_cast<int>(host_path.size()))
        return RET_ERROR(SCE_FIOS_ERROR_PATH_TOO_LONG);
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *state = emuenv.kernel.obj_store.get<FiosDirectoryState>();
    const std::lock_guard lock(state->mutex);
    const auto process = state->processes.find(&mem);
    if (process != state->processes.end() && process->second.size() >= FIOS_DH_MAX)
        return RET_ERROR(SCE_FIOS_ERROR_CANT_ALLOCATE_DH);

    SceUID fd = -1;
    const int result = CALL_EXPORT(sceFiosKernelOverlayDHOpenSyncForDriver, &fd, host_path.data(), static_cast<SceUInt8>(min_order), static_cast<SceUInt8>(max_order));
    if (result < 0) {
        if (result == static_cast<int>(SCE_ERROR_ERRNO_ENOTDIR))
            return RET_ERROR(SCE_FIOS_ERROR_NOT_A_DIRECTORY);
        if (result == static_cast<int>(SCE_ERROR_ERRNO_ENOENT) || result == static_cast<int>(SCE_ERROR_ERRNO_ENODEV))
            return RET_ERROR(SCE_FIOS_ERROR_BAD_PATH);
        return result;
    }
    const Address address = alloc(mem, sizeof(SceFiosKernelDH), "SceFiosKernelDH");
    if (!address) {
        CALL_EXPORT(sceFiosKernelOverlayDHCloseSyncForDriver, fd);
        return RET_ERROR(SCE_FIOS_ERROR_CANT_ALLOCATE_DH);
    }
    SceFiosKernelDH handle{};
    handle.magic = fios_dh_magic;
    handle.pid = identity->pid;
    handle.fd = fd;
    std::copy_n(host_path.data(), length + 1, handle.path);
    const Ptr<SceFiosKernelDH> guest_handle(address);
    if (!write_guest_memory(mem, address, &handle, sizeof(handle))
        || !write_guest_memory(mem, out_dh.address(), &guest_handle, sizeof(guest_handle))) {
        free(mem, address);
        CALL_EXPORT(sceFiosKernelOverlayDHCloseSyncForDriver, fd);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    state->processes[&mem].emplace(address, fd);
    return 0;
}

EXPORT(int, ksceFiosKernelOverlayDHReadSync, Ptr<SceFiosKernelDH> dh, Ptr<SceIoDirent> dirent) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!dirent)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    auto &mem = context->thread->cpu->mem;
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *state = emuenv.kernel.obj_store.get<FiosDirectoryState>();
    const std::lock_guard lock(state->mutex);
    const auto process = state->processes.find(&mem);
    if (process == state->processes.end())
        return RET_ERROR(SCE_FIOS_ERROR_BAD_DH);
    const auto it = process->second.find(dh.address());
    if (it == process->second.end() || !valid_fios_directory_handle(mem, dh, identity->pid, it->second))
        return RET_ERROR(SCE_FIOS_ERROR_BAD_DH);
    if (!is_writable_addr_len(mem, dirent.address(), sizeof(SceIoDirent)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceIoDirent entry{};
    const int result = CALL_EXPORT(sceFiosKernelOverlayDHReadSyncForDriver, it->second, &entry);
    if (result != 0)
        return result;
    if (!write_guest_memory(mem, dirent.address(), &entry, sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, ksceFiosKernelOverlayDHCloseSync, Ptr<SceFiosKernelDH> dh) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto &mem = context->thread->cpu->mem;
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *state = emuenv.kernel.obj_store.get<FiosDirectoryState>();
    const std::lock_guard lock(state->mutex);
    const auto process = state->processes.find(&mem);
    if (process == state->processes.end())
        return RET_ERROR(SCE_FIOS_ERROR_BAD_DH);
    const auto it = process->second.find(dh.address());
    if (it == process->second.end() || !valid_fios_directory_handle(mem, dh, identity->pid, it->second))
        return RET_ERROR(SCE_FIOS_ERROR_BAD_DH);
    const int result = CALL_EXPORT(sceFiosKernelOverlayDHCloseSyncForDriver, it->second);
    if (result < 0)
        return result;
    process->second.erase(it);
    if (process->second.empty())
        state->processes.erase(process);
    free(mem, dh.address());
    return 0;
}

EXPORT(int, ksceFiosKernelOverlayAdd, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    return CALL_EXPORT(_sceFiosKernelOverlayAdd, pOverlay, pOutID);
}

EXPORT(int, ksceFiosKernelOverlayAddForProcess, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, pid, pOverlay, pOutID);
}

EXPORT(int, ksceFiosKernelOverlayGetInfo, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfo, id, pOutOverlay);
}

EXPORT(int, ksceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, pid, id, pOutOverlay);
}

EXPORT(int, ksceFiosKernelOverlayGetList, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const void> args) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetList, pid, min_order, max_order, args);
}

EXPORT(int, ksceFiosKernelOverlayGetRecommendedScheduler) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayModify) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayModifyForProcess) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayRemove, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemove, id);
}

EXPORT(int, ksceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, pid, id);
}

EXPORT(int, ksceFiosKernelOverlayResolveSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceSize maxPath) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriver, pid, resolveFlag, pInPath, pOutPath, maxPath);
}

EXPORT(int, ksceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveWithRangeSync, pid, resolveFlag, pInPath, opt);
}

EXPORT(int, ksceFiosKernelOverlayThreadIsDisabled) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadIsDisabled);
}

EXPORT(int, ksceFiosKernelOverlayThreadSetDisabled, int disabled) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadSetDisabled, disabled);
}

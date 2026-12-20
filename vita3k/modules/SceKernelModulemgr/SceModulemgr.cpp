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

#include "SceModulemgr.h"
#include <io/functions.h>
#include <kernel/load_self.h>
#include <kernel/state.h>

#include <modules/module_parent.h>
#include <util/lock_and_find.h>

#include <array>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceModulemgr);

// The size of the copy a module syscall makes of its path, with the terminator
constexpr SceSize MODULE_PATH_SIZE = 0x400;

// The system software version Vita3K reports, 3.65
constexpr SceUInt SYSTEM_SW_VERSION = 0x03650011;

// Copies a module path from the app to out. A byte the app can't read gives INVALID_MEMORY_ACCESS
// and a path with no terminator in its first MODULE_PATH_SIZE bytes gives NAMETOOLONG.
static int copy_module_path(const MemState &mem, Ptr<const char> path, std::array<char, MODULE_PATH_SIZE> &out) {
    const int length = strncpy_from_guest(mem, out.data(), path.address(), out.size());
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (length == static_cast<int>(out.size()))
        return SCE_KERNEL_ERROR_MODULEMGR_NAMETOOLONG;
    return SCE_KERNEL_OK;
}

// The size at the start of the option is copied in first, then the path
EXPORT(SceUID, _sceKernelLoadModule, Ptr<const char> path, int flags, Ptr<const SceKernelLMOption> option) {
    TRACY_FUNC(_sceKernelLoadModule, path, flags, option);
    if (option && !is_valid_addr_len(emuenv.mem, option.address(), sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::array<char, MODULE_PATH_SIZE> module_path;
    if (const int error = copy_module_path(emuenv.mem, path, module_path); error < 0)
        return RET_ERROR(error);
    return load_module(emuenv, module_path.data());
}

// Writes the status back after a module syscall, which fails the call when it isn't mapped
static int write_status(EmuEnvState &emuenv, const char *export_name, Ptr<SceInt32> out, SceInt32 status, int result) {
    if (!out)
        return result;
    if (!copy_to_guest(emuenv.mem, out.address(), &status, sizeof(status)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

// Tells if a module syscall's option is set but the bytes the syscall copies of it aren't mapped
static bool is_unreadable(const MemState &mem, Ptr<const void> option, SceSize size) {
    return option && !is_valid_addr_len(mem, option.address(), size);
}

// The module syscalls copy their block in first, then the option. They take only load flag 0x10
// and no start or stop flags, a load copies its path after that check, and a start or stop needs
// the status pointer. The module id is looked up before those checks, and the status is written
// back after the call, 0 after an error.
EXPORT(SceUID, _sceKernelLoadStartModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelLoadStartModule, path, args, argp, opt);
    if (!is_valid_addr_len(emuenv.mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(emuenv.mem);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    SceUID result;
    std::array<char, MODULE_PATH_SIZE> module_path;
    if (block.flags & ~0x10)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else if (const int error = copy_module_path(emuenv.mem, path, module_path); error < 0)
        result = RET_ERROR(error);
    else
        result = kernel_load_start_module(emuenv, export_name, module_path.data(), args, argp, &status);
    return write_status(emuenv, export_name, block.status, status, result);
}

// Open takes only the flags 0, 0x10 and 0x100000, checked before the path is copied. The shared
// load past the checks isn't implemented.
EXPORT(SceUID, _sceKernelOpenModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelOpenModule, path, args, argp, opt);
    SceKernelModuleCall_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceUID result;
    std::array<char, MODULE_PATH_SIZE> module_path;
    if (block.flags != 0 && block.flags != 0x10 && block.flags != 0x100000)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else if (const int error = copy_module_path(emuenv.mem, path, module_path); error < 0)
        result = RET_ERROR(error);
    else
        result = UNIMPLEMENTED();
    return write_status(emuenv, export_name, block.status, 0, result);
}

// Close looks the module id up before it checks the flags, and takes no flags. The stop and unload
// past the checks isn't implemented.
EXPORT(int, _sceKernelCloseModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelCloseModule, uid, args, argp, opt);
    SceKernelModuleCall_opt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    int result;
    if (!lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex))
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else
        result = UNIMPLEMENTED();
    return write_status(emuenv, export_name, block.status, 0, result);
}

EXPORT(int, _sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStartModule, uid, args, argp, opt);
    if (!is_valid_addr_len(emuenv.mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(emuenv.mem);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceKernelStartModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    int result;
    if (!lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex))
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else if (!block.status)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    else
        result = kernel_start_module(emuenv, export_name, uid, args, argp, &status);
    return write_status(emuenv, export_name, block.status, status, result);
}

EXPORT(int, _sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopModule, uid, args, argp, opt);
    if (!is_valid_addr_len(emuenv.mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(emuenv.mem);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceKernelStopModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    int result;
    if (!lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex))
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else if (!block.status)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    else
        result = kernel_stop_module(emuenv, export_name, uid, args, argp, &status);
    return write_status(emuenv, export_name, block.status, status, result);
}

EXPORT(int, _sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopUnloadModule, uid, args, argp, opt);
    if (!is_valid_addr_len(emuenv.mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(emuenv.mem);
    if (is_unreadable(emuenv.mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    int result;
    if (!lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex))
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else
        result = kernel_stop_unload_module(emuenv, export_name, uid, args, argp, &status);
    return write_status(emuenv, export_name, block.status, status, result);
}

EXPORT(int, _sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt) {
    TRACY_FUNC(_sceKernelUnloadModule);
    if (!lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    return unload_module(emuenv, uid);
}

// The system version with every bit of its build number set
EXPORT(SceUInt32, sceKernelGetAllowedSdkVersionOnSystem) {
    TRACY_FUNC(sceKernelGetAllowedSdkVersionOnSystem);
    return SYSTEM_SW_VERSION | 0xFFF;
}

EXPORT(int, sceKernelGetLibraryInfoByNID) {
    TRACY_FUNC(sceKernelGetLibraryInfoByNID);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetModuleIdByAddr, Ptr<void> addr) {
    TRACY_FUNC(sceKernelGetModuleIdByAddr, addr);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);

    for (const auto &module : emuenv.kernel.loaded_modules) {
        for (auto &segment : module.second->info.segments) {
            const auto segment_address_begin = segment.vaddr.address();
            const auto segment_address_end = segment_address_begin + segment.memsz;
            if (addr.address() > segment_address_begin && addr.address() < segment_address_end) {
                return module.first;
            }
        }
    }

    return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NOENT);
}

EXPORT(int, sceKernelGetModuleInfo, SceUID modid, Ptr<SceKernelModuleInfo> info) {
    TRACY_FUNC(sceKernelGetModuleInfo, modid, info);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);

    auto module = emuenv.kernel.loaded_modules.find(modid);
    if (module == emuenv.kernel.loaded_modules.end()) {
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }

    if (!copy_to_guest(emuenv.mem, info.address(), &module->second->info, sizeof(SceKernelModuleInfo)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetModuleList, int flags, Ptr<SceUID> modids, Ptr<SceSize> num) {
    TRACY_FUNC(sceKernelGetModuleList, flags, modids, num);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    // With no list the call returns the module count
    if (!modids)
        return static_cast<int>(emuenv.kernel.loaded_modules.size());

    SceSize capacity = 0;
    if (!copy_from_guest(emuenv.mem, &capacity, num.address(), sizeof(capacity)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    // for Maidump main module should be the last module
    SceSize count = 0;
    SceUID main_module_id = 0;
    for (auto &[module_id, module] : emuenv.kernel.loaded_modules) {
        if (count == capacity)
            break;
        if (module->info.path == "app0:" + emuenv.self_path) {
            main_module_id = module_id;
            continue;
        }
        if (!copy_to_guest(emuenv.mem, modids.address() + count * sizeof(SceUID), &module_id, sizeof(module_id)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        count++;
    }
    if (main_module_id != 0 && count < capacity) {
        if (!copy_to_guest(emuenv.mem, modids.address() + count * sizeof(SceUID), &main_module_id, sizeof(main_module_id)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        count++;
    }
    if (!copy_to_guest(emuenv.mem, num.address(), &count, sizeof(count)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

// Only the size word is copied in, and the whole info goes back when the size is right
EXPORT(int, sceKernelGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info) {
    TRACY_FUNC(sceKernelGetSystemSwVersion, info);
    SceKernelSystemSwVersion version{};
    if (!copy_from_guest(emuenv.mem, &version.size, info.address(), sizeof(version.size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (version.size != sizeof(version))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    // The version string is the major and minor numbers of the version's top half, "3.65"
    const SceUInt major = ((SYSTEM_SW_VERSION >> 28) & 0xF) * 10 + ((SYSTEM_SW_VERSION >> 24) & 0xF);
    const SceUInt minor = ((SYSTEM_SW_VERSION >> 20) & 0xF) * 10 + ((SYSTEM_SW_VERSION >> 16) & 0xF);
    fmt::format_to_n(version.versionString, sizeof(version.versionString) - 1, "{}.{:02}", major, minor);
    version.version = SYSTEM_SW_VERSION;
    if (!copy_to_guest(emuenv.mem, info.address(), &version, sizeof(version)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelInhibitLoadingModule) {
    TRACY_FUNC(sceKernelInhibitLoadingModule);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelIsCalledFromSysModule) {
    TRACY_FUNC(sceKernelIsCalledFromSysModule);
    return UNIMPLEMENTED();
}

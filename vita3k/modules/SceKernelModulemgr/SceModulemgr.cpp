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
#include <cpu/state.h>
#include <io/functions.h>
#include <kernel/load_self.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include "../SceAppMgr/SceAppMgr.h"
#include <appmgr/functions.h>
#include <modules/module_parent.h>
#include <modules/system_version.h>
#include <util/lock_and_find.h>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceModulemgr);

// The size of the copy a module syscall makes of its path, with the terminator
constexpr SceSize MODULE_PATH_SIZE = 0x400;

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
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        if (const SceInt32 error = emuenv.kernel.check_primary_module_loader(thread_id))
            return RET_ERROR(error);
    }
    if (option && !is_valid_addr_len(mem, option.address(), sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::array<char, MODULE_PATH_SIZE> module_path;
    if (const int error = copy_module_path(mem, path, module_path); error < 0)
        return RET_ERROR(error);
    if (emuenv.kernel.is_primary_address_space(mem))
        return load_module(emuenv, module_path.data());
    IOState *io = find_process_io(emuenv, mem);
    if (!io)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    return load_module(emuenv, mem, *io, module_path.data());
}

static int write_status(MemState &mem, Ptr<SceInt32> out, SceInt32 status, int result) {
    const char *export_name = __FUNCTION__;
    if (!out)
        return result;
    if (!copy_to_guest(mem, out.address(), &status, sizeof(status)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

static bool is_unreadable(const MemState &mem, Ptr<const void> option, SceSize size) {
    return option && !is_valid_addr_len(mem, option.address(), size);
}

static SceUID kernel_start_module(EmuEnvState &emuenv, MemState &mem, SceUID module_id, SceSize args, Ptr<const void> argp, int *pRes) {
    const char *export_name = __FUNCTION__;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &mem)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    const ModuleStatus result = start_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (pRes)
        *pRes = static_cast<int>(*result);
    return SCE_KERNEL_OK;
}

static int kernel_stop_module(EmuEnvState &emuenv, MemState &mem, SceUID module_id, SceSize args, Ptr<const void> argp, int *pRes) {
    const char *export_name = __FUNCTION__;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &mem)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    const ModuleStatus result = stop_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (pRes)
        *pRes = static_cast<int>(*result);
    return SCE_KERNEL_OK;
}

static bool module_loader_allowed(EmuEnvState &emuenv, const ThreadStatePtr &caller, MemState &mem, int &error) {
    if (emuenv.kernel.is_primary_address_space(mem)) {
        error = emuenv.kernel.check_primary_module_loader(caller->id);
        return error == SCE_KERNEL_OK;
    }
    return true;
}

EXPORT(SceUID, _sceKernelLoadStartModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelLoadStartModule, path, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    LOG_TRACE("_sceKernelLoadStartModule(path:{}, args:{}, argp:{}, opt:{})", to_debug_str(mem, path), args, to_debug_str(mem, argp), to_debug_str(mem, opt));
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    SceUID result;
    if (block.flags & ~0x10) {
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    } else {
        std::array<char, MODULE_PATH_SIZE> module_path;
        if (const int path_error = copy_module_path(mem, path, module_path); path_error < 0)
            return write_status(mem, block.status, status, RET_ERROR(path_error));
        if (std::string_view(module_path.data()).contains("rgpluginsgm_psvita"))
            return write_status(mem, block.status, status, SCE_KERNEL_ERROR_MODULEMGR_INVALID_TYPE);
        IOState *io = nullptr;
        const bool primary = emuenv.kernel.is_primary_address_space(mem);
        if (!primary)
            io = find_process_io(emuenv, mem);
        if (primary || io) {
            const SceUID module_id = primary ? load_module(emuenv, module_path.data()) : load_module(emuenv, mem, *io, module_path.data());
            if (module_id < 0) {
                result = module_id;
            } else if (const int start_error = kernel_start_module(emuenv, mem, module_id, args, argp, reinterpret_cast<int *>(&status)); start_error < 0) {
                const int unload_error = unload_module(emuenv, mem, module_id);
                result = unload_error < 0 ? unload_error : start_error;
            } else {
                result = module_id;
            }
        } else {
            LOG_ERROR("Cannot load module '{}' without process IO state", module_path.data());
            result = RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    }
    const SceUID final_result = write_status(mem, block.status, status, result);
    LOG_TRACE("_sceKernelLoadStartModule returned {} (module status {})", final_result, status);
    return final_result;
}

EXPORT(SceUID, _sceKernelOpenModule, Ptr<const char> path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelOpenModule, path, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    SceKernelModuleCall_opt block;
    if (!copy_from_guest(mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (is_unreadable(mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    if (block.flags != 0 && block.flags != 0x10 && block.flags != 0x100000)
        return write_status(mem, block.status, status, RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS));
    std::array<char, MODULE_PATH_SIZE> module_path;
    if (const int path_error = copy_module_path(mem, path, module_path); path_error < 0)
        return write_status(mem, block.status, status, RET_ERROR(path_error));
    if (std::string_view(module_path.data()).contains("rgpluginsgm_psvita"))
        return write_status(mem, block.status, status, SCE_KERNEL_ERROR_MODULEMGR_INVALID_TYPE);
    const bool primary = emuenv.kernel.is_primary_address_space(mem);
    IOState *io = primary ? nullptr : find_process_io(emuenv, mem);
    if (!primary && !io)
        return write_status(mem, block.status, status, RET_ERROR(SCE_KERNEL_ERROR_ERROR));
    const SceUID module_id = primary ? load_module(emuenv, module_path.data()) : load_module(emuenv, mem, *io, module_path.data());
    if (module_id < 0) {
        LOG_TRACE("_sceKernelOpenModule load failed with {}", module_id);
        return write_status(mem, block.status, status, module_id);
    }
    LOG_TRACE("_sceKernelOpenModule loaded {}", module_id);
    const int start_result = kernel_start_module(emuenv, mem, module_id, args, argp, &status);
    if (start_result < 0) {
        const int unload_error = unload_module(emuenv, mem, module_id);
        const int result = unload_error < 0 ? unload_error : start_result;
        LOG_TRACE("_sceKernelOpenModule start failed with {} (unload {})", start_result, unload_error);
        return write_status(mem, block.status, status, result);
    }
    LOG_TRACE("_sceKernelOpenModule returned {} (start status {})", module_id, start_result);
    return write_status(mem, block.status, status, module_id);
}

EXPORT(int, _sceKernelCloseModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelCloseModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    SceKernelModuleCall_opt block;
    if (!copy_from_guest(mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (is_unreadable(mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto module = lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    int result;
    if (!module || module->address_space != &mem)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else
        result = UNIMPLEMENTED();
    return write_status(mem, block.status, 0, result);
}

EXPORT(int, _sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStartModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    LOG_TRACE("_sceKernelStartModule(uid:{}, args:{}, argp:{}, opt:{})", uid, args, to_debug_str(mem, argp), to_debug_str(mem, opt));
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelStartModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    const auto module = lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    const int result = !module || module->address_space != &mem ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID)
        : block.flags                                           ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS)
        : !block.status                                         ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT)
                                                                : kernel_start_module(emuenv, mem, uid, args, argp, &status);
    const int final_result = write_status(mem, block.status, status, result);
    LOG_TRACE("_sceKernelStartModule returned {} (module status {})", final_result, status);
    return final_result;
}

EXPORT(int, _sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelStopModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    const auto module = lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    const int result = !module || module->address_space != &mem ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID)
        : block.flags                                           ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS)
        : !block.status                                         ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT)
                                                                : kernel_stop_module(emuenv, mem, uid, args, argp, &status);
    return write_status(mem, block.status, status, result);
}

EXPORT(int, _sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopUnloadModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelULMOption)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (block.option && Ptr<const SceKernelULMOption>(block.option.address()).get(mem)->size != sizeof(SceKernelULMOption))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    SceInt32 status = 0;
    const auto module = lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    int result;
    if (!module || module->address_space != &mem)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    else if (block.flags)
        result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    else {
        result = kernel_stop_module(emuenv, mem, uid, args, argp, &status);
        if (result >= 0)
            result = unload_module(emuenv, mem, uid);
    }
    return write_status(mem, block.status, status, result);
}

EXPORT(int, _sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt) {
    TRACY_FUNC(_sceKernelUnloadModule);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        if (const SceInt32 error = emuenv.kernel.check_primary_module_loader(thread_id))
            return RET_ERROR(error);
    }
    return unload_module(emuenv, mem, uid);
}

// The system version with every bit of its build number set
EXPORT(SceUInt32, sceKernelGetAllowedSdkVersionOnSystem) {
    TRACY_FUNC(sceKernelGetAllowedSdkVersionOnSystem);
    return get_installed_system_version(emuenv.vita_fs_path) | 0xFFF;
}

EXPORT(int, sceKernelGetLibraryInfoByNID) {
    TRACY_FUNC(sceKernelGetLibraryInfoByNID);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetModuleIdByAddr, Ptr<void> addr) {
    TRACY_FUNC(sceKernelGetModuleIdByAddr, addr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);

    for (const auto &module : emuenv.kernel.loaded_modules) {
        if (module.second->address_space != &caller->cpu->mem)
            continue;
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
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const SceKernelModulePtr module = lock_and_find(modid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &caller->cpu->mem) {
        return RET_ERROR(SCE_KERNEL_ERROR_LIBRARYDB_NO_MOD);
    }

    if (!copy_to_guest(mem, info.address(), &module->info, sizeof(SceKernelModuleInfo)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetModuleList, int flags, Ptr<SceUID> modids, Ptr<SceSize> num) {
    TRACY_FUNC(sceKernelGetModuleList, flags, modids, num);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    // With no list the call returns the module count
    if (!modids)
        return static_cast<int>(std::ranges::count_if(emuenv.kernel.loaded_modules, [&](const auto &entry) { return entry.second->address_space == &mem; }));

    SceSize capacity = 0;
    if (!copy_from_guest(mem, &capacity, num.address(), sizeof(capacity)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    // for Maidump main module should be the last module
    SceSize count = 0;
    SceUID main_module_id = 0;
    for (auto &[module_id, module] : emuenv.kernel.loaded_modules) {
        if (module->address_space != &mem)
            continue;
        if (count == capacity)
            break;
        if ((module->flags & SCE_KERNEL_MODULE_FLAG_MAIN) || module->info.path == "app0:" + emuenv.self_path) {
            main_module_id = module_id;
            continue;
        }
        if (!copy_to_guest(mem, modids.address() + count * sizeof(SceUID), &module_id, sizeof(module_id)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        count++;
    }
    if (main_module_id != 0 && count < capacity) {
        if (!copy_to_guest(mem, modids.address() + count * sizeof(SceUID), &main_module_id, sizeof(main_module_id)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        count++;
    }
    if (!copy_to_guest(mem, num.address(), &count, sizeof(count)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info) {
    TRACY_FUNC(sceKernelGetSystemSwVersion, info.address());
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    SceKernelSystemSwVersion result{};
    if (!copy_from_guest(mem, &result.size, info.address(), sizeof(result.size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (result.size != sizeof(result))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const uint32_t version = get_installed_system_version(emuenv.vita_fs_path);
    const std::string version_string = format_system_version(version);
    std::copy_n(version_string.data(), std::min(version_string.size(), sizeof(result.versionString) - 1), result.versionString);
    result.version = version;
    if (!copy_to_guest(mem, info.address(), &result, sizeof(result)))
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

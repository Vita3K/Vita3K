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

#include "io/functions.h"
#include "io/io.h"

#include <modules/module_parent.h>
#include <modules/secondary_imports.h>

#include <cpu/arm.h>
#include <cpu/state.h>
#include <emuenv/state.h>
#include <io/device.h>
#include <io/state.h>
#include <io/vfs.h>
#include <kernel/load_self.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/load_module.h>
#include <nids/functions.h>
#include <packages/license.h>
#include <packages/sce_types.h>
#include <util/find.h>
#include <util/fs.h>
#include <util/lock_and_find.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

static constexpr bool LOG_UNK_NIDS_ALWAYS = false;
static constexpr bool STOP_ON_UNISOLATED_SECONDARY_IMPORT = false;
static std::mutex driver_callbacks_mutex;
static std::map<std::pair<KernelState *, uint32_t>, GuestCallbackRegistration> driver_callbacks;
static std::atomic_bool remoteplay_error_value_traced{ false };

static void trace_remoteplay_error_value(EmuEnvState &emuenv, CPUState &cpu, SceUID thread_id, uint32_t nid,
    std::string_view direction, uint8_t reg, uint32_t value) {
    if (value != 0x80108D31 || remoteplay_error_value_traced.load(std::memory_order_relaxed))
        return;

    bool expected = false;
    if (!remoteplay_error_value_traced.compare_exchange_strong(expected, true, std::memory_order_relaxed))
        return;

    const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
    LOG_ERROR("[RP-ERROR-TRACE] first HLE {} R{} contains 0x80108D31: PID {} thread {} import {} ({}), PC {}, LR {}",
        direction, reg, process_id, thread_id, import_name(nid), log_hex(nid), log_hex(cpu.get_pc()), log_hex(cpu.get_lr()));
}

static SceKernelModulePtr find_loaded_module_by_id(KernelState &kernel, const MemState &mem, SceUID module_id) {
    const SceKernelModulePtr module = lock_and_find(module_id, kernel.loaded_modules, kernel.mutex);
    return module && module->address_space == &mem ? module : SceKernelModulePtr{};
}

static SceKernelModulePtr find_loaded_module_by_path(KernelState &kernel, const MemState &mem, const std::string &path) {
    const std::lock_guard<std::mutex> lock(kernel.mutex);
    for (const auto &[module_id, module] : kernel.loaded_modules) {
        if (module->address_space == &mem && module->info.path == path)
            return module;
    }
    return {};
}

static constexpr uint32_t sce_np_activity_post_status_nid = 0xBC7FDC77;

static void set_np_activity_post_status_trace_target(MemState &mem, const SceKernelModulePtr &module) {
    if (!mem.trace_np_activity_post_status || !module || std::string_view(module->info.module_name) != "SceNpActivity")
        return;

    const Address entry = find_module_export(mem, *module, sce_np_activity_post_status_nid) & ~Address{ 1 };
    if (!entry) {
        LOG_WARN("[NpActivity LLE] sceNpActivityPostStatus export not found in module {}", module->info.path);
        return;
    }

    mem.trace_np_activity_post_status_pc = entry;
}

#define LIBRARY(name) extern const LibraryInitFn import_library_init_##name;
#include <modules/library_init_list.inc>
#undef LIBRARY

#define VAR_NID(name, nid) extern const ImportVarFactory import_##name;
#define NID(name, nid) extern const ImportFn import_##name;
#include <nids/nids.inc>
#undef NID
#undef VAR_NID

struct EmuEnvState;

static const ImportFn *resolve_import(uint32_t nid) {
    switch (nid) {
#define VAR_NID(name, nid)
#define NID(name, nid) \
    case nid:          \
        return &import_##name;
#include <nids/nids.inc>
#undef NID
#undef VAR_NID
    default:
        return nullptr;
    }
}

bool has_hle_implementation(uint32_t nid) {
    return resolve_import(nid) != nullptr;
}

struct VarExport {
    uint32_t nid;
    ImportVarFactory factory;
};

bool init_exported_vars(EmuEnvState &emuenv, MemState &mem) {
    const auto var_exports = std::to_array<VarExport>({
#define NID(name, nid)
#define VAR_NID(name, nid) \
    {                      \
        nid,               \
        import_##name      \
    },
#include <nids/nids.inc>
#undef VAR_NID
#undef NID
    });

    std::vector<ExportedVariableDefinition> definitions;
    definitions.reserve(var_exports.size());
    for (const auto &var : var_exports) {
        definitions.push_back({ var.nid, [&emuenv, factory = var.factory](MemState &target_mem, std::span<const Address> preferred_addresses) {
                                   return factory(emuenv, target_mem, preferred_addresses);
                               } });
    }
    return initialize_exported_variables(emuenv.kernel, mem, definitions);
}

Ptr<void> create_vtable(const std::vector<uint32_t> &nids, MemState &mem) {
    // we need 4 bytes for the function pointer and 12 bytes for the syscall
    const uint32_t vtable_size = nids.size() * 4 * sizeof(uint32_t);
    Ptr<void> vtable = Ptr<void>(alloc(mem, vtable_size, "vtable"));
    uint32_t *function_pointer = vtable.cast<uint32_t>().get(mem);
    uint32_t *function_svc = function_pointer + nids.size();
    uint32_t function_location = vtable.address() + nids.size() * sizeof(uint32_t);
    for (uint32_t nid : nids) {
        *function_pointer = function_location;
        // encode svc call
        function_svc[0] = arm::ARM_SVC; // Call our interrupt hook.
        function_svc[1] = arm::ARM_MOV_PC_LR; // Return to the caller.
        function_svc[2] = nid; // Our interrupt hook will read this.

        function_pointer++;
        function_svc += 3;
        function_location += 3 * sizeof(uint32_t);
    }
    return vtable;
}

Ptr<void> get_client_vtable(KernelState &kernel, MemState &mem) {
    if (!kernel.client_vtable) {
        kernel.client_vtable = create_vtable({
                                                 0x101C93F8, // destroy
                                                 0xA22C3E01, // connect
                                                 0xEC73331C, // disconnect
                                                 0xD484D36D, // terminateConnection
                                                 0x28BD5F19, // invokeSyncMethod
                                                 0x73C72FBB, // invokeSyncMethod
                                                 0xAFD10F3B, // invokeAsyncMethod
                                                 0x387AFA3F, // invokeAsyncMethod
                                                 0xF8C2B8BA, // tryGetResult
                                                 0x4EBB01A2, // tryGetResult
                                                 0x8FF23C3C, // pollEventFlag
                                                 0x45C32034, // waitEventFlag
                                                 0x004F48ED, // getUserData
                                                 0xA3E650B0, // getMsg
                                                 0x60EFADE7, // tryGetMsg
                                                 0xA5AA193C, // ~Client
                                             },
            mem);
    }

    return kernel.client_vtable;
}

static void log_import_call(char emulation_level, uint32_t nid, SceUID thread_id, const std::unordered_set<uint32_t> &nid_blacklist, Address lr) {
    if (!nid_blacklist.contains(nid)) {
        const char *const name = import_name(nid);
        LOG_TRACE("[{}LE] TID: {:<3} FUNC: {} {} at {}", emulation_level, thread_id, log_hex(nid), name, log_hex(lr));
    }
}

bool register_driver_callback(EmuEnvState &emuenv, SceUID thread_id, uint32_t nid, Ptr<void> callback, Ptr<void> argument) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot register driver callback {} from unknown thread {}", log_hex(nid), thread_id);
        return false;
    }

    const std::lock_guard lock(driver_callbacks_mutex);
    driver_callbacks[{ &emuenv.kernel, nid }] = { &caller->cpu->mem, callback.address(), argument.address() };
    return true;
}

CallResult call_import(EmuEnvState &emuenv, CPUState &cpu, uint32_t nid, SceUID thread_id) {
    const ImportFn *fn = resolve_import(nid);
    if (fn && !emuenv.kernel.is_primary_address_space(cpu.mem)
        && !secondary_import_allowed(nid, cpu.get_reg(0), cpu.get_reg(1), cpu.get_reg(2))) {
        if (STOP_ON_UNISOLATED_SECONDARY_IMPORT) {
            LOG_ERROR("Stopping secondary thread {}: HLE import {} ({}) is not isolated (r0={}, r1={}, r2={}, r3={})",
                thread_id, import_name(nid), log_hex(nid), log_hex(cpu.get_reg(0)), log_hex(cpu.get_reg(1)),
                log_hex(cpu.get_reg(2)), log_hex(cpu.get_reg(3)));
            const auto thread = emuenv.kernel.get_thread(thread_id);
            if (thread)
                thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_NOT_IMPLEMENTED));
            return { .regs = { static_cast<uint32_t>(SCE_KERNEL_ERROR_NOT_IMPLEMENTED) }, .count = 1 };
        }
        const uint64_t occurrence = cpu.mem.record_secondary_import_warning(nid);
        if (secondary_import_should_log(occurrence)) {
            LOG_WARN("Executing non-isolated HLE import {} ({}) on secondary thread {} (r0={}, r1={}, r2={}, r3={}); further occurrences suppressed for this process",
                import_name(nid), log_hex(nid), thread_id, log_hex(cpu.get_reg(0)), log_hex(cpu.get_reg(1)),
                log_hex(cpu.get_reg(2)), log_hex(cpu.get_reg(3)));
        }
    }
    // HLE - call our C++ function
    if (emuenv.kernel.debugger.watch_import_calls) {
        const std::unordered_set<uint32_t> hle_nid_blacklist = {
            0xB295EB61, // sceKernelGetTLSAddr
            0x46E7BE7B, // sceKernelLockLwMutex
            0x91FA6614, // sceKernelUnlockLwMutex
        };
        auto lr = cpu.get_lr();
        log_import_call('H', nid, thread_id, hle_nid_blacklist, lr);
    }
    if (fn) {
        const CallResult result = (*fn)(emuenv, cpu, thread_id);
        if (!remoteplay_error_value_traced.load(std::memory_order_relaxed)) {
            for (uint8_t reg = 0; reg < result.count; ++reg) {
                trace_remoteplay_error_value(emuenv, cpu, thread_id, nid, "return", reg, result.regs[reg]);
                if (remoteplay_error_value_traced.load(std::memory_order_relaxed))
                    break;
            }
        }
        return result;
    }

    if (!emuenv.missing_nids.contains(nid) || LOG_UNK_NIDS_ALWAYS) {
        const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
        if (!thread)
            return { .regs = { static_cast<uint32_t>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID) }, .count = 1 };
        LOG_ERROR("Import function for NID {} not found (thread name: {}, thread ID: {}, PC: {}, LR: {})",
            log_hex(nid), thread->name, thread_id, log_hex(cpu.get_pc()), log_hex(cpu.get_lr()));
        if (!LOG_UNK_NIDS_ALWAYS)
            emuenv.missing_nids.insert(nid);
    }
    // A missing function returns 0
    return { .regs = { 0 }, .count = 1 };
}

struct SceKernelBootimageModules {
    Ptr<const char> path;
    Ptr<const void> data;
    SceSize size;
};

struct SceKernelBootimageInfo {
    SceSize number;
    Ptr<const SceKernelBootimageModules> list;
};

constexpr uint32_t nid_sceKernelBootimageInfo = 0x9C08E88A;

SceUID load_hle_module_stub(EmuEnvState &emuenv, MemState &mem, const std::string &module_path, uint32_t module_load_flags) {
    if (const auto loaded = find_loaded_module_by_path(emuenv.kernel, mem, module_path))
        return loaded->info.modid;

    const auto module_name = fs::path(module_path).stem().string();
    const SceKernelModulePtr kernel_module = std::make_shared<KernelModule>(mem);
    kernel_module->set_state(ModuleState::loaded);
    kernel_module->module_flags = (module_load_flags & 0x8000) != 0 ? 0x1000 : 0;
    auto *module_info = &kernel_module->info;
    module_info->size = sizeof(*module_info);
    strncpy(module_info->path, module_path.c_str(), sizeof(module_info->path) - 1);
    strncpy(module_info->module_name, module_name.c_str(), 28);

    const SceUID uid = emuenv.kernel.get_next_uid();
    module_info->modid = uid;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        emuenv.kernel.loaded_modules[uid] = kernel_module;
    }
    return uid;
}

SceUID load_module(EmuEnvState &emuenv, const std::string &module_path, uint16_t flags, bool is_shared) {
    const std::optional<uint16_t> module_flags = flags ? std::optional<uint16_t>(flags) : std::nullopt;
    return load_module(emuenv, emuenv.mem, emuenv.io, module_path, nullptr, !is_shared, is_shared ? 0x8000u : 0u, is_shared, module_flags);
}

static bool is_shared_firmware_preload(std::string_view path) {
    return path == "vs0:sys/external/libshellsvc.suprx"
        || path == "vs0:sys/external/libcdlg.suprx"
        || path == "vs0:sys/external/libdbg.suprx"
        || path == "vs0:sys/external/libSceFt2.suprx"
        || path == "vs0:sys/external/libpvf.suprx";
}

SceUID load_module(EmuEnvState &emuenv, MemState &mem, IOState &io, const std::string &module_path, const uint8_t *license_key, bool allow_process_tls, uint32_t module_load_flags, bool is_shared, std::optional<uint16_t> module_flags) {
    const auto apply_module_flags = [&](SceUID module_id) -> SceUID {
        if (module_id < 0 || !module_flags)
            return module_id;
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto it = emuenv.kernel.loaded_modules.find(module_id);
        if (it == emuenv.kernel.loaded_modules.end() || it->second->address_space != &mem) {
            LOG_ERROR("Cannot apply flags {} to loaded module {}", log_hex(*module_flags), module_id);
            return SCE_KERNEL_ERROR_MODULEMGR_NO_MOD;
        }
        it->second->flags = *module_flags;
        return module_id;
    };

    if (const auto loaded = find_loaded_module_by_path(emuenv.kernel, mem, module_path)) {
        set_np_activity_post_status_trace_target(mem, loaded);
        return apply_module_flags(loaded->info.modid);
    }

    if (is_shared) {
        if (const auto shared_module = load_shared_self(emuenv.kernel, mem, module_path, allow_process_tls, module_load_flags)) {
            const SceUID module_id = *shared_module;
            if (module_id < 0) {
                if (module_id != SCE_KERNEL_ERROR_NO_MEMORY)
                    return module_id;
                LOG_WARN("Shared module {} cannot use its source addresses; retrying with the target process image", module_path);
            } else {
                const SceUID flagged_module_id = apply_module_flags(module_id);
                if (flagged_module_id < 0)
                    return flagged_module_id;
                const auto module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
                set_np_activity_post_status_trace_target(mem, module);
                LOG_INFO("Shared module {} (at \"{}\") loaded", module->info.module_name, module_path);
                return module_id;
            }
        }
    }

    LOG_INFO("Loading module \"{}\"", module_path);
    const auto app_device = device::get_device(io.app_path);
    const bool is_firmware_app = app_device == VitaIoDevice::vs0 || app_device == VitaIoDevice::pd0;
    if (!is_firmware_app && module_path.starts_with("vs0:sys/external/")) {
        // check if module is LLEd or not
        // check only for this path because app modules are always LLEd and os0 modules can be loaded only by developer.
        const auto module_name = fs::path(module_path).stem().string();
        if (!is_lle_module(module_name, emuenv)) {
            LOG_INFO("Module {} is HLE. Skipping load.", module_name);
            return apply_module_flags(load_hle_module_stub(emuenv, mem, module_path, module_load_flags));
        }
    }

    const auto load_module_data = [&](const void *module_data) -> SceUID {
        const bool shell_original = emuenv.kernel.is_primary_address_space(mem)
            && (module_path == "vs0:sys/external/libpaf.suprx"
                || (emuenv.io.app_path == "vs0:vsh/shell" && is_shared_firmware_preload(module_path)));
        const bool capture_shared_initial_segments = is_shared || shell_original;
        SceUID module_id = load_self(emuenv.kernel, mem, module_data, module_path, emuenv.log_path / "elfdumps" / io.title_id, capture_shared_initial_segments, allow_process_tls, module_load_flags, module_flags.value_or(0));

        if (module_id >= 0) {
            module_id = apply_module_flags(module_id);
        }

        if (module_id >= 0) {
            const auto module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
            set_np_activity_post_status_trace_target(mem, module);
            LOG_INFO("Module {} (at \"{}\") loaded", module->info.module_name, module_path);
        } else {
            LOG_ERROR("Failed to load module {}", module_path);
        }

        return module_id;
    };

    const auto system_path = expand_path(io, module_path.c_str(), emuenv.vita_fs_path);

    if (module_path.starts_with("os0:kd/")) {
        if (!fs::exists(system_path)) {
            const auto bootimage = find_loaded_module_by_path(emuenv.kernel, mem, "os0:kd/bootimage.skprx");
            if (!bootimage) {
                LOG_ERROR("Cannot load {} from bootimage: bootimage is not loaded", module_path);
                return SCE_ERROR_ERRNO_ENOENT;
            }
            const Address bootimage_address = find_module_export(mem, *bootimage, nid_sceKernelBootimageInfo);
            if (!bootimage_address) {
                LOG_ERROR("Cannot load {} from bootimage: SceKernelBootimageInfo export was not found", module_path);
                return SCE_ERROR_ERRNO_ENOENT;
            }
            SceKernelBootimageInfo *bootimage_info = Ptr<SceKernelBootimageInfo>(bootimage_address).get(mem);
            if (bootimage_info) {
                for (SceSize i = 0; i < bootimage_info->number; i++) {
                    const SceKernelBootimageModules &module_content = bootimage_info->list.get(mem)[i];
                    if (module_content.path && module_content.data && module_content.size > 0) {
                        if (module_content.path.get(mem) == module_path) {
                            // Load the module from the boot image
                            return load_module_data(module_content.data.get(mem));
                        }
                    }
                }
            }
        }
    }

    vfs::FileBuffer module_buffer;
    const bool read_module = (module_path.starts_with("app0:") && io.virtual_pfs_mounts.contains(vfs::application_game_data_base_key)) || module_path.starts_with("addcont0:")
        ? read_file_to_buffer(io, module_path.c_str(), emuenv.vita_fs_path, module_buffer, "load_module")
        : fs_utils::read_data(system_path, module_buffer);
    if (!read_module) {
        LOG_ERROR("Failed to read module file {}", module_path);
        return SCE_ERROR_ERRNO_ENOENT;
    }

    const auto identity = emuenv.kernel.get_process_identity(mem);
    const uint8_t *key = license_key;
    if (!key && identity && identity->self_license_key)
        key = identity->self_license_key->data();
    if (!key && emuenv.kernel.is_primary_address_space(mem)) {
        const auto license = emuenv.license.rif.find(io.title_id);
        if (license != emuenv.license.rif.end())
            key = reinterpret_cast<const uint8_t *>(license->second.key1);
    }
    const auto module_name_start = module_path.find_last_of(":/");
    const auto module_name = module_path.substr(module_name_start == std::string::npos ? 0 : module_name_start + 1);
    const bool is_main_executable = identity && module_name == identity->self_name;
    std::optional<SceSelfAuthInfo> auth_info;
    std::optional<SceSelfEbootParam> eboot_param;
    module_buffer = decrypt_fself(module_buffer, key, is_main_executable ? &auth_info : nullptr,
        is_main_executable ? &eboot_param : nullptr);
    if (module_buffer.empty()) {
        LOG_ERROR("Failed to decrypt module file {}", module_path);
        return SCE_ERROR_ERRNO_ENOENT;
    }

    if (is_main_executable) {
        std::string repatch_source;
        {
            std::lock_guard lock(io.overlay_mutex);
            if (io.repatch_overlay_id >= 0) {
                for (const auto &overlay : io.overlays) {
                    if (overlay.id == io.repatch_overlay_id) {
                        repatch_source = overlay.src;
                        break;
                    }
                }
            }
        }
        if (!repatch_source.empty()) {
            const auto repatch_directory = expand_path(io, repatch_source.c_str(), emuenv.vita_fs_path);
            const auto patched_eboot = repatch_directory / "eboot.bin";
            std::error_code ec;
            const bool has_patched_eboot = !repatch_directory.empty() && fs_utils::is_plain_component(repatch_directory)
                && fs::is_regular_file(patched_eboot, ec);
            if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
                LOG_WARN("Cannot inspect rePatch eboot '{}': {}", patched_eboot, ec.message());
            if (has_patched_eboot && !ec && fs_utils::is_plain_component(patched_eboot)) {
                const auto self_auth_path = repatch_directory / "self_auth.bin";
                ec.clear();
                const bool has_self_auth = fs::exists(self_auth_path, ec);
                if (ec) {
                    LOG_WARN("Cannot inspect rePatch SELF authentication file '{}': {}", self_auth_path, ec.message());
                } else if (has_self_auth) {
                    std::vector<uint8_t> self_auth_data;
                    if (!fs_utils::is_plain_component(self_auth_path)) {
                        LOG_WARN("Ignoring invalid rePatch SELF authentication file '{}'", self_auth_path);
                    } else if (!fs_utils::read_data(self_auth_path, self_auth_data)) {
                        LOG_WARN("Cannot read rePatch SELF authentication file '{}'", self_auth_path);
                    } else if (self_auth_data.size() != sizeof(SceSelfAuthInfo)) {
                        LOG_WARN("Ignoring rePatch SELF authentication file '{}' with size {} (expected {})",
                            self_auth_path, self_auth_data.size(), sizeof(SceSelfAuthInfo));
                    } else {
                        SceSelfAuthInfo repatch_auth_info{};
                        std::memcpy(&repatch_auth_info, self_auth_data.data(), sizeof(repatch_auth_info));
                        if (auth_info && auth_info->programAuthorityId == repatch_auth_info.programAuthorityId) {
                            auth_info->capability = repatch_auth_info.capability;
                            auth_info->attribute = repatch_auth_info.attribute;
                        } else {
                            LOG_WARN("rePatch SELF authentication authority does not match '{}'", patched_eboot);
                        }
                    }
                }
            }
        }
    }

    const SceUID module_id = load_module_data(module_buffer.data());
    if (module_id < 0)
        return module_id;
    if (is_main_executable) {
        if (eboot_param) {
            if (!emuenv.kernel.set_process_identity_eboot_param(mem, *eboot_param)) {
                LOG_ERROR("Failed to register SELF eboot parameters for {}", module_path);
            } else {
                const auto updated_identity = emuenv.kernel.get_process_identity(mem);
                if (!updated_identity) {
                    LOG_ERROR("Process identity disappeared after loading SELF parameters for {}", module_path);
                } else {
                    LOG_DEBUG("Loaded SELF eboot parameters (attribute={}, app_mem_size={} KiB, budget type {}, budget ID {}) for process {}",
                        log_hex(eboot_param->attribute), eboot_param->app_mem_size_kb, updated_identity->budget_name(),
                        log_hex(updated_identity->budget_id), updated_identity->pid);
                }
            }
        } else {
            LOG_WARN("SELF eboot parameters were not available for main executable {}", module_path);
        }
        if (!auth_info) {
            LOG_WARN("SELF authentication info was not available for main executable {}", module_path);
        } else if (!emuenv.kernel.set_process_identity_auth_info(mem, *auth_info)) {
            LOG_ERROR("Failed to register SELF authentication info for {}", module_path);
        } else {
            LOG_DEBUG("Loaded SELF authentication info for process {}", identity->pid);
        }
    }

    return module_id;
}

bool preload_process_modules(EmuEnvState &emuenv, MemState &mem, IOState &io, const uint8_t *license_key) {
    SceUInt32 disabled = 0;
    const auto process_param = emuenv.kernel.get_process_param(mem);
    if (process_param) {
        constexpr Address process_preload_disabled_offset = static_cast<Address>(offsetof(SceProcessParam, process_preload_disabled));
        if (process_param.address() > std::numeric_limits<Address>::max() - process_preload_disabled_offset) {
            LOG_ERROR("Invalid process parameter address {}", log_hex(process_param.address()));
            return false;
        }
        const Address address = process_param.address() + process_preload_disabled_offset;
        const GuestMemoryRange param_range{ address, sizeof(SceUInt32) };
        const auto param_pin = pin_guest_memory(mem, std::span(&param_range, 1));
        if (!param_pin) {
            LOG_ERROR("Invalid process preload parameters at {}", log_hex(address));
            return false;
        }
        SceUInt32 disabled_address = 0;
        for (size_t i = 0; i < sizeof(disabled_address); ++i)
            disabled_address |= static_cast<SceUInt32>(*Ptr<const uint8_t>(address + static_cast<Address>(i)).get(mem)) << (i * 8);
        unpin_guest_memory(mem, param_pin);
        if (disabled_address) {
            const GuestMemoryRange disabled_range{ disabled_address, sizeof(disabled) };
            const auto disabled_pin = pin_guest_memory(mem, std::span(&disabled_range, 1));
            if (!disabled_pin) {
                LOG_ERROR("Invalid process preload flags at {}", log_hex(disabled_address));
                return false;
            }
            for (size_t i = 0; i < sizeof(disabled); ++i)
                disabled |= static_cast<SceUInt32>(*Ptr<const uint8_t>(disabled_address + static_cast<Address>(i)).get(mem)) << (i * 8);
            unpin_guest_memory(mem, disabled_pin);
        }
    }

    std::vector<std::string> paths;
    const auto add = [&](SceUInt32 flag, SceSysmoduleModuleId id, const char *name, bool from_app) {
        if (disabled & flag)
            return;
        if (is_lle_module(name, emuenv)) {
            const auto filename = fmt::format("{}.suprx", name);
            const auto app_path = fmt::format("app0:sce_module/{}", filename);
            if (from_app && fs::exists(expand_path(io, app_path.c_str(), emuenv.vita_fs_path)))
                paths.push_back(app_path);
            else if (fs::exists(emuenv.vita_fs_path / "vs0/sys/external" / filename))
                paths.push_back(fmt::format("vs0:sys/external/{}", filename));
        }
        if (id != SCE_SYSMODULE_INVALID) {
            const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
            emuenv.kernel.loaded_sysmodules[&mem][id] = {};
        }
    };
    const auto app_device = device::get_device(io.app_path);
    paths.emplace_back("os0:kd/bootimage.skprx");
    paths.emplace_back("os0:kd/npdrm.skprx");
    paths.emplace_back("os0:kd/sysmodule.skprx");
    paths.emplace_back("os0:kd/processmgr.skprx");
    paths.emplace_back("os0:kd/rtc.skprx");
    paths.emplace_back("os0:kd/ss_mgr.skprx");
    // paths.emplace_back("os0:kd/appmgr.skprx");
    // paths.emplace_back("os0:kd/regmgr.skprx");
    // paths.emplace_back("os0:kd/update_mgr.skprx");
    // paths.emplace_back("os0:kd/smsc_proxy.skprx");
    // paths.emplace_back("os0:kd/authmgr.skprx");
    add(0x00010000, SCE_SYSMODULE_INVALID, "libc", true);
    add(0x00020000, SCE_SYSMODULE_DBG, "libdbg", false);
    bool success = true;
    if (emuenv.io.app_path == "vs0:vsh/shell" && io.app_path != "vs0:vsh/shell") {
        add(0x00080000, SCE_SYSMODULE_INVALID, "libshellsvc", false);
        add(0x00100000, SCE_SYSMODULE_INVALID, "libcdlg", false);
        /*constexpr char nonpdrm_path[] = "ur0:taiHen/NoNpDrm.skprx";
        const SceUID module_id = load_hle_module_stub(emuenv, emuenv.mem, nonpdrm_path);
        if (module_id < 0) {
            LOG_ERROR("Failed to preload HLE module stub {}", nonpdrm_path);
            success = false;
        } else {
            LOG_INFO("Preloaded HLE module stub {} with UID {}", nonpdrm_path, module_id);
        }*/
    }
    add(0x00200000, SCE_SYSMODULE_FIOS2, "libfios2", true);
    add(0x00400000, SCE_SYSMODULE_APPUTIL, "apputil", false);
    add(0x00800000, SCE_SYSMODULE_INVALID, "libSceFt2", false);
    add(0x01000000, SCE_SYSMODULE_INVALID, "libpvf", false);
    add(0x02000000, SCE_SYSMODULE_PERF, "libperf", false);

    const auto identity = emuenv.kernel.get_process_identity(mem);
    for (const auto &path : paths) {
        if (identity)
            LOG_INFO("Process {} preloading module {}", identity->pid, path);
        const uint16_t module_flags = path.starts_with("os0:kd/") ? 0 : SCE_KERNEL_MODULE_FLAG_PRELOAD;
        const bool shared_preload = emuenv.io.app_path == "vs0:vsh/shell"
            && !emuenv.kernel.is_primary_address_space(mem) && is_shared_firmware_preload(path);
        const auto result = load_module(emuenv, mem, io, path, license_key, true, shared_preload ? 0x8000u : 0u, shared_preload, module_flags);
        if (result < 0) {
            LOG_ERROR("Failed to load preloaded module {}", path);
            if (!path.starts_with("os0:kd/"))
                success = false;
            continue;
        }
        if (path == "os0:kd/bootimage.skprx") {
            const auto bootimage = find_loaded_module_by_id(emuenv.kernel, mem, result);
            if (!bootimage) {
                LOG_ERROR("Loaded bootimage module {} is not registered", result);
                success = false;
                continue;
            }
            const ModuleStatus status = start_module(emuenv, *bootimage);
            if (!status || *status != SCE_KERNEL_START_SUCCESS) {
                LOG_ERROR("Failed to initialize bootimage before loading its embedded modules: {}",
                    status ? log_hex(*status) : log_hex(status.error()));
                success = false;
            }
        }
    }
    return success;
}

int unload_module(EmuEnvState &emuenv, SceUID module_id) {
    return unload_module(emuenv, emuenv.mem, module_id);
}

int unload_module(EmuEnvState &emuenv, MemState &mem, SceUID module_id) {
    const auto module = find_loaded_module_by_id(emuenv.kernel, mem, module_id);
    if (!module) {
        const char *export_name = __FUNCTION__;
        return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_MOD);
    }
    ModuleState previous_state;
    {
        // Only a module that isn't started can go
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto it = emuenv.kernel.loaded_modules.find(module_id);
        if (it == emuenv.kernel.loaded_modules.end() || it->second != module)
            return SCE_KERNEL_ERROR_MODULEMGR_NO_MOD;
        if (module->state != ModuleState::loaded && module->state != ModuleState::stopped)
            return SCE_KERNEL_ERROR_MODULEMGR_NOT_STOPPED;
        previous_state = module->state;
        module->set_state(ModuleState::none);
    }
    LOG_INFO("Unloading module {} ({})", module_id, module->info.module_name);
    int result;
    if (module->info.segments[0].memsz == 0) {
        const std::lock_guard<std::mutex> linker_lock(emuenv.kernel.module_linker_mutex);
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto it = emuenv.kernel.loaded_modules.find(module_id);
        if (it == emuenv.kernel.loaded_modules.end() || it->second != module) {
            LOG_ERROR("Cannot unload module {} because it is no longer registered", module_id);
            result = SCE_KERNEL_ERROR_MODULEMGR_NO_MOD;
        } else if (module->startup_references.load() != 0) {
            LOG_ERROR("Cannot unload module {} while process startup is using it", module_id);
            result = SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
        } else {
            LOG_WARN("Module {} has no segments, skipping unload", module->info.module_name);
            emuenv.kernel.loaded_modules.erase(it);
            return 0;
        }
    } else {
        result = unload_self(emuenv.kernel, mem, *module);
    }
    if (result < 0) {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        const auto it = emuenv.kernel.loaded_modules.find(module_id);
        if (it != emuenv.kernel.loaded_modules.end() && it->second == module && module->state == ModuleState::none)
            module->set_state(previous_state);
        return result;
    }
    if (result == 0 && std::string_view(module->info.module_name) == "SceNpActivity")
        mem.trace_np_activity_post_status_pc = 0;
    return result;
}

// Tells if a program's modules get the game stack size, a retail game or an unsafe homebrew
static bool is_game_program(uint64_t auth_id) {
    return ((auth_id >> 32) & 0xFFF00000) == 0x21000000 || auth_id == UNSAFE_HOMEBREW_AUTH_ID;
}

// Runs a module's start or stop function on a thread of its own and returns what it returned
static ModuleStatus run_module_entry(EmuEnvState &emuenv, const KernelModule &module, MemState &mem, Ptr<const void> entry, Address thread_param, SceSize args, Ptr<const void> argp) {
    const std::string name = fmt::format("{} EntryCall", module.info.module_name);
    // Only a game's own modules get the bigger stack
    const auto identity = emuenv.kernel.get_process_identity(mem);
    const uint64_t auth_id = identity && identity->self_auth_info ? identity->self_auth_info->programAuthorityId : emuenv.kernel.auth_id;
    const bool game_stack = is_game_program(auth_id) && !(module.flags & SCE_KERNEL_MODULE_FLAG_PRELOAD);
    SceInt32 priority = SCE_KERNEL_DEFAULT_PRIORITY_USER;
    SceSize stack_size = game_stack ? SCE_KERNEL_MODULE_ENTRY_STACK_SIZE_GAME : SCE_KERNEL_MODULE_ENTRY_STACK_SIZE;
    SceInt32 affinity = SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT;
    // The module's own thread parameters replace all three, a block that can't be read is ignored
    if (thread_param && is_valid_addr_len(mem, thread_param, sizeof(SceKernelModuleThreadParam))) {
        const SceKernelModuleThreadParam &param = *Ptr<const SceKernelModuleThreadParam>(thread_param).get(mem);
        if (param.size == 4) {
            priority = param.priority;
            stack_size = param.stack_size;
            affinity = param.cpu_affinity_mask;
            if (!is_user_priority(priority, identity && identity->is_game_budget()))
                return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_PRIORITY);
            if (affinity & ~SCE_KERNEL_CPU_MASK_USER_ALL)
                return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_CPU_AFFINITY_MASK);
            if (stack_size == 0 || stack_size > SCE_KERNEL_THREAD_STACK_SIZE_MAX)
                return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE);
        }
    }
    const auto thread = emuenv.kernel.create_thread(mem, name, entry, priority, affinity, stack_size, SCE_KERNEL_ATTR_SUSPEND_ENDS_WAITS);
    if (!thread)
        return std::unexpected(thread.error());

    const ModuleStatus status = (*thread)->start_and_wait(args, argp.cast<void>());
    (*thread)->remove();
    return status;
}

static bool is_skipped(uint8_t index);
static bool is_sysmodule_dependency_referenced(KernelState &kernel, const MemState &mem, SceUID uid);

bool load_sys_module(EmuEnvState &emuenv, MemState &mem, IOState &io, SceSysmoduleModuleId module_id) {
    const auto &id = sysmodule_ids[module_id];
    std::vector<SceUID> loaded_uids;
    std::vector<SceUID> started_uids;
    const auto rollback = [&] {
        for (auto it = started_uids.rbegin(); it != started_uids.rend(); ++it) {
            if (is_sysmodule_dependency_referenced(emuenv.kernel, mem, *it))
                continue;
            if (const auto module = find_loaded_module_by_id(emuenv.kernel, mem, *it)) {
                if (const ModuleStatus status = stop_module(emuenv, *module); !status)
                    LOG_WARN("Could not stop system module dependency {} during rollback: {}", *it, status.error());
            }
        }
        for (auto it = loaded_uids.rbegin(); it != loaded_uids.rend(); ++it) {
            if (is_sysmodule_dependency_referenced(emuenv.kernel, mem, *it))
                continue;
            if (unload_module(emuenv, mem, *it) < 0)
                LOG_ERROR("Could not unload system module dependency {}", *it);
        }
    };

    for (size_t i = 0; i < id.modules.size(); ++i) {
        const uint8_t index = id.modules[id.modules.size() - i - 1];
        if (is_skipped(index))
            continue;
        const SysmoduleModule &module_info = sysmodule_modules[index];
        if (!is_lle_module(module_info.name, emuenv))
            continue;
        const char *prefix = (module_info.flags & SYSMODULE_MODULE_APP0) ? "app0:sce_module/" : "vs0:sys/external/";
        std::string module_path = fmt::format("{}{}.suprx", prefix, module_info.name);
        const bool is_shared = (module_info.flags & SYSMODULE_MODULE_SHARED) != 0;
        SceUID uid = load_module(emuenv, mem, io, module_path, nullptr, !is_shared, is_shared ? 0x8000u : 0u, is_shared);
        if (uid == SCE_ERROR_ERRNO_ENOENT && module_id == SCE_SYSMODULE_ULT && prefix[0] == 'a')
            uid = load_module(emuenv, mem, io, fmt::format("vs0:sys/external/{}.suprx", module_info.name));
        if (uid < 0) {
            rollback();
            return false;
        }
        if (std::ranges::find(loaded_uids, uid) != loaded_uids.end())
            continue;
        const auto module = find_loaded_module_by_id(emuenv.kernel, mem, uid);
        if (!module) {
            rollback();
            return false;
        }
        if (is_sysmodule_dependency_referenced(emuenv.kernel, mem, uid)) {
            loaded_uids.push_back(uid);
            continue;
        }
        {
            const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
            if (module->state == ModuleState::resident)
                continue;
        }
        loaded_uids.push_back(uid);
        const ModuleStatus status = start_module(emuenv, *module);
        if (!status || *status != SCE_KERNEL_START_SUCCESS) {
            rollback();
            return false;
        }
        started_uids.push_back(uid);
    }

    std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    emuenv.kernel.loaded_sysmodules[&mem][module_id] = std::move(loaded_uids);
    return true;
}

int unload_sys_module(EmuEnvState &emuenv, MemState &mem, SceSysmoduleModuleId module_id) {
    const char *export_name = __FUNCTION__;
    std::vector<SceUID> loaded_uids;
    {
        std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
        const auto process = emuenv.kernel.loaded_sysmodules.find(&mem);
        if (process == emuenv.kernel.loaded_sysmodules.end())
            return RET_ERROR(SCE_SYSMODULE_ERROR_UNLOADED);
        const auto it = process->second.find(module_id);
        if (it == process->second.end())
            return RET_ERROR(SCE_SYSMODULE_ERROR_UNLOADED);
        loaded_uids = std::move(it->second);
        process->second.erase(it);
    }
    std::ranges::reverse(loaded_uids);
    for (const SceUID uid : loaded_uids) {
        if (is_sysmodule_dependency_referenced(emuenv.kernel, mem, uid))
            continue;
        const auto module = find_loaded_module_by_id(emuenv.kernel, mem, uid);
        if (!module)
            return RET_ERROR(SCE_SYSMODULE_ERROR_FATAL);
        const ModuleStatus status = stop_module(emuenv, *module);
        if (!status)
            return RET_ERROR(status.error());
    }
    for (const SceUID uid : loaded_uids) {
        if (is_sysmodule_dependency_referenced(emuenv.kernel, mem, uid))
            continue;
        if (unload_module(emuenv, mem, uid) < 0)
            return RET_ERROR(SCE_SYSMODULE_ERROR_FATAL);
    }
    return 0;
}

// Sets a module's state under the kernel lock
static void set_module_state(EmuEnvState &emuenv, KernelModule &module, ModuleState state) {
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    module.set_state(state);
}

ModuleStatus start_module(EmuEnvState &emuenv, KernelModule &module, SceSize args, Ptr<const void> argp) {
    MemState &mem = *module.address_space;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        switch (module.state) {
        case ModuleState::loaded:
            break;
        case ModuleState::none:
            return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_NO_MOD);
        case ModuleState::stopped:
            return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_STOPPED);
        default:
            return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_STARTED);
        }
        module.set_state(ModuleState::starting);
    }
    // The libraries registered before one that fails stay registered
    if (const int error = link_module(emuenv.kernel, mem, module); error < 0) {
        LOG_ERROR("Module {} can't link: {}", module.info.module_name, log_hex(error));
        set_module_state(emuenv, module, ModuleState::loaded);
        return std::unexpected(error);
    }
    ModuleStatus status = SCE_KERNEL_START_SUCCESS;
    if (module.info.start_entry && !(module.flags & SCE_KERNEL_MODULE_FLAG_MAIN)) {
        LOG_DEBUG("Running module_start of library: {} at address {}", module.info.module_name, log_hex(module.info.start_entry.address()));
        status = run_module_entry(emuenv, module, mem, module.info.start_entry, module.start_thread_param, args, argp);
        if (!status) {
            LOG_ERROR("Module {} can't run its module_start: {}", module.info.module_name, log_hex(status.error()));
            unlink_module(emuenv.kernel, mem, module, true);
            set_module_state(emuenv, module, ModuleState::loaded);
            return status;
        }
        LOG_INFO("Module {} (at \"{}\") module_start returned {}", module.info.module_name, module.info.path, log_hex(*status));
    }
    // A failed start leaves the module loaded, one with nothing to keep resident is unloaded. Both
    // take its libraries even with strong imports linked to them.
    if (*status == SCE_KERNEL_START_FAILED) {
        LOG_ERROR("Module {} did not start successfully!", module.info.module_name);
        unlink_module(emuenv.kernel, mem, module, true);
        set_module_state(emuenv, module, ModuleState::loaded);
        return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_START_FAILED);
    }
    if (*status == SCE_KERNEL_START_NO_RESIDENT) {
        unlink_module(emuenv.kernel, mem, module, true);
        set_module_state(emuenv, module, ModuleState::stopped);
        unload_module(emuenv, mem, module.info.modid);
    } else
        set_module_state(emuenv, module, ModuleState::resident);
    return status;
}

ModuleStatus stop_module(EmuEnvState &emuenv, KernelModule &module, SceSize args, Ptr<const void> argp) {
    MemState &mem = *module.address_space;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        switch (module.state) {
        case ModuleState::resident:
            break;
        case ModuleState::stopped:
            return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_STOPPED);
        default:
            return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_NOT_STARTED);
        }
        module.set_state(ModuleState::stopping);
    }
    ModuleStatus status = SCE_KERNEL_STOP_SUCCESS;
    if (module.info.stop_entry) {
        LOG_DEBUG("Running module_stop of library: {} at address {}", module.info.module_name, log_hex(module.info.stop_entry.address()));
        status = run_module_entry(emuenv, module, mem, module.info.stop_entry, module.stop_thread_param, args, argp);
        if (!status) {
            LOG_ERROR("Module {} can't run its module_stop: {}", module.info.module_name, log_hex(status.error()));
            set_module_state(emuenv, module, ModuleState::resident);
            return status;
        }
        LOG_INFO("Module {} (at \"{}\") module_stop returned {}", module.info.module_name, module.info.path, log_hex(*status));
    }
    // A failed stop keeps the module started
    if (*status == SCE_KERNEL_STOP_FAIL) {
        LOG_ERROR("Module {} did not stop successfully!", module.info.module_name);
        set_module_state(emuenv, module, ModuleState::resident);
        return std::unexpected(SCE_KERNEL_ERROR_MODULEMGR_STOP_FAIL);
    }
    // A library a strong import links to keeps the module started, the libraries before it stay
    // unregistered
    if (const int error = unlink_module(emuenv.kernel, mem, module, false); error < 0) {
        LOG_ERROR("Module {} can't unlink: {}", module.info.module_name, log_hex(error));
        set_module_state(emuenv, module, ModuleState::resident);
        return std::unexpected(error);
    }
    set_module_state(emuenv, module, ModuleState::stopped);
    return status;
}

int kernel_start_module(EmuEnvState &emuenv, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status) {
    // The status is 0 unless module_start ran
    if (status)
        *status = 0;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    const ModuleStatus result = start_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (status)
        *status = *result;
    return SCE_KERNEL_OK;
}

int kernel_stop_module(EmuEnvState &emuenv, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status) {
    // The status is 0 unless module_stop ran
    if (status)
        *status = 0;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    const ModuleStatus result = stop_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (status)
        *status = *result;
    return 0;
}

SceUID kernel_load_start_module(EmuEnvState &emuenv, const char *export_name, const char *path, SceSize args, Ptr<const void> argp, SceInt32 *status) {
    // Is workaround for fix crash on loading "rgpluginsgm_psvita" module, relate issue #1095 on github, delete this after fix it.
    if (std::string_view(path).contains("rgpluginsgm_psvita")) {
        LOG_WARN("Bypass load this module: {}", path);
        return SCE_KERNEL_ERROR_MODULEMGR_INVALID_TYPE;
    }

    const SceUID module_id = load_module(emuenv, path);
    if (module_id < 0)
        return module_id;
    // A start that fails unloads the module again
    if (const int error = kernel_start_module(emuenv, export_name, module_id, args, argp, status); error < 0) {
        if (const int unload_error = unload_module(emuenv, module_id); unload_error < 0)
            return unload_error;
        return error;
    }
    return module_id;
}

int kernel_stop_unload_module(EmuEnvState &emuenv, MemState &mem, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status) {
    if (status)
        *status = 0;
    const auto module = find_loaded_module_by_id(emuenv.kernel, mem, module_id);
    if (!module)
        return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_MOD);
    const ModuleStatus result = stop_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (status)
        *status = *result;
    return unload_module(emuenv, mem, module_id);
}

// Modules sysmodule skips, those for development mode or dipsw settings. Vita3K is a retail
// with no dipsw set, and takes every game as built with 1.80 or later, which skips the
// np_message_padding module.
static bool is_skipped(uint8_t index) {
    constexpr uint8_t NP_MESSAGE_PADDING = 38;
    const SysmoduleModule &module = sysmodule_modules[index];
    if (index == NP_MESSAGE_PADDING || (module.flags == SYSMODULE_MODULE_NONE && !module.name))
        return true;
    return module.flags & (SYSMODULE_MODULE_DEVELOPMENT | SYSMODULE_MODULE_DIPSW_D4 | SYSMODULE_MODULE_DIPSW_C2);
}

static bool is_sysmodule_dependency_referenced(KernelState &kernel, const MemState &mem, SceUID uid) {
    const std::lock_guard<std::mutex> guard(kernel.mutex);
    const auto process = kernel.loaded_sysmodules.find(&mem);
    if (process == kernel.loaded_sysmodules.end())
        return false;
    return std::ranges::any_of(process->second, [uid](const auto &sysmodule) {
        return std::ranges::find(sysmodule.second, uid) != sysmodule.second.end();
    });
}

// Loads and starts the modules of an id that aren't loaded yet. A failure keeps the modules loaded
// so far and a later load goes on from the module that failed. result gets the start status of the
// last module started.
static SceInt32 load_sysmodule_id(EmuEnvState &emuenv, const SysmoduleId &id, SysmoduleSlot &slot, SceSize args, Ptr<const void> argp, int *result) {
    if (slot.count) {
        slot.count++;
        return SCE_KERNEL_OK;
    }
    if (!(id.flags & SYSMODULE_ID_ARGS)) {
        args = 0;
        argp = Ptr<const void>{};
    }
    while (slot.progress < id.modules.size()) {
        const uint8_t index = id.modules[id.modules.size() - slot.progress - 1];
        SysmoduleRecord &record = emuenv.kernel.sysmodules.records[index];
        if (record.count) {
            record.count++;
        } else if (is_skipped(index)) {
            record = { 1, -1 };
        } else {
            const SysmoduleModule &module = sysmodule_modules[index];
            const char *const prefix = (module.flags & SYSMODULE_MODULE_APP0) ? "app0:sce_module/" : "vs0:sys/external/";
            const bool is_shared = (module.flags & SYSMODULE_MODULE_SHARED) != 0;
            const SceUID uid = load_module(emuenv, fmt::format("{}{}.suprx", prefix, module.name), SCE_KERNEL_MODULE_FLAG_PRELOAD, is_shared);
            if (uid < 0)
                return uid;
            const auto loaded = lock_and_find(uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
            if (!loaded)
                return SCE_KERNEL_ERROR_MODULEMGR_NO_MOD;
            // A module whose start fails stays loaded and isn't recorded
            const ModuleStatus status = start_module(emuenv, *loaded, args, argp);
            if (!status)
                return status.error();
            if (result)
                *result = static_cast<int>(*status);
            record = { 1, uid };
        }
        slot.progress++;
    }
    slot.count = 1;
    return SCE_KERNEL_OK;
}

// Stops and unloads the modules of an id that no other loaded id uses, newest first. A stop that
// fails keeps that module and the ones before it, and a later unload goes on from it.
static SceInt32 unload_sysmodule_id(EmuEnvState &emuenv, const SysmoduleId &id, SysmoduleSlot &slot) {
    if (slot.count) {
        if (--slot.count)
            return SCE_KERNEL_OK;
    } else if (!slot.progress)
        return SCE_SYSMODULE_ERROR_UNLOADED;
    while (slot.progress) {
        const uint8_t index = id.modules[id.modules.size() - slot.progress];
        SysmoduleRecord &record = emuenv.kernel.sysmodules.records[index];
        if (!record.count) {
            slot.count = 1;
            return SCE_SYSMODULE_ERROR_UNLOADED;
        }
        if (--record.count == 0 && record.uid != -1) {
            SceInt32 error = SCE_KERNEL_ERROR_MODULEMGR_NO_MOD;
            if (const auto module = lock_and_find(record.uid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex)) {
                const ModuleStatus status = stop_module(emuenv, *module);
                error = status ? unload_module(emuenv, record.uid) : status.error();
            }
            if (error < 0) {
                record.count++;
                slot.count++;
                return error;
            }
        }
        slot.progress--;
    }
    return SCE_KERNEL_OK;
}

static bool is_sysmodule_id_loaded(const SysmoduleId &id, const SysmoduleSlot &slot) {
    return slot.count && slot.progress == id.modules.size();
}

SceInt32 load_sys_module(EmuEnvState &emuenv, SceSysmoduleModuleId module_id) {
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    return load_sysmodule_id(emuenv, sysmodule_ids[module_id], sysmodules.ids[module_id], 0, Ptr<const void>{}, nullptr);
}

SceInt32 unload_sys_module(EmuEnvState &emuenv, SceSysmoduleModuleId module_id) {
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    return unload_sysmodule_id(emuenv, sysmodule_ids[module_id], sysmodules.ids[module_id]);
}

bool is_sys_module_loaded(EmuEnvState &emuenv, SceSysmoduleModuleId module_id) {
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    return is_sysmodule_id_loaded(sysmodule_ids[module_id], sysmodules.ids[module_id]);
}

SceInt32 load_sys_module_internal_with_arg(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id, SceSize args, Ptr<void> argp, int *retcode) {
    const uint16_t index = module_id & 0xFFFF;
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    if (retcode)
        *retcode = 0;
    const SysmoduleId &id = sysmodule_internal_ids[index];
    SysmoduleSlot &slot = sysmodules.internal_ids[index];
    const SceInt32 result = load_sysmodule_id(emuenv, id, slot, args, argp, retcode);
    if (module_id == SCE_SYSMODULE_INTERNAL_PAF && result < 0) {
        LOG_ERROR("Internal PAF sysmodule load failed with {} after {}/{} dependencies", log_hex(static_cast<uint32_t>(result)), slot.progress, id.modules.size());
        if (slot.progress < id.modules.size()) {
            const uint8_t failed_index = id.modules[id.modules.size() - slot.progress - 1];
            LOG_ERROR("Internal PAF sysmodule failed at dependency {} ({})", failed_index, sysmodule_modules[failed_index].name);
        }
    }
    return result;
}

SceInt32 unload_sys_module_internal(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id) {
    const uint16_t index = module_id & 0xFFFF;
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    return unload_sysmodule_id(emuenv, sysmodule_internal_ids[index], sysmodules.internal_ids[index]);
}

bool is_sys_module_internal_loaded(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id) {
    const uint16_t index = module_id & 0xFFFF;
    Sysmodules &sysmodules = emuenv.kernel.sysmodules;
    const std::lock_guard<std::mutex> lock(sysmodules.mutex);
    return is_sysmodule_id_loaded(sysmodule_internal_ids[index], sysmodules.internal_ids[index]);
}

bool load_sys_module_internal_with_arg(EmuEnvState &emuenv, MemState &mem, IOState &io, SceSysmoduleInternalModuleId module_id, SceSize args, Ptr<void> argp, int *retcode) {
    const uint16_t index = static_cast<uint16_t>(module_id) & 0xFFFF;
    if (index >= SYSMODULE_INTERNAL_COUNT)
        return false;
    const SysmoduleId &id = sysmodule_internal_ids[index];
    std::vector<SceUID> loaded_uids;
    std::vector<SceUID> started_uids;
    if (retcode)
        *retcode = 0;
    const auto rollback = [&] {
        for (auto it = started_uids.rbegin(); it != started_uids.rend(); ++it) {
            if (const auto module = find_loaded_module_by_id(emuenv.kernel, mem, *it)) {
                if (const ModuleStatus status = stop_module(emuenv, *module); !status)
                    LOG_WARN("Could not stop internal system module {} during rollback: {}", *it, status.error());
            }
        }
        for (auto it = loaded_uids.rbegin(); it != loaded_uids.rend(); ++it) {
            if (unload_module(emuenv, mem, *it) < 0)
                LOG_ERROR("Could not unload internal system module {} after a load failure", *it);
        }
    };

    for (size_t i = 0; i < id.modules.size(); ++i) {
        const uint8_t module_index = id.modules[id.modules.size() - i - 1];
        if (is_skipped(module_index))
            continue;
        const auto &module_info = sysmodule_modules[module_index];
        if (!is_lle_module(module_info.name, emuenv))
            continue;
        std::string module_path = fmt::format("{}{}.suprx",
            (module_info.flags & SYSMODULE_MODULE_APP0) ? "app0:sce_module/" : "vs0:sys/external/", module_info.name);
        const bool is_shared = (module_info.flags & SYSMODULE_MODULE_SHARED) != 0;
        const auto loaded_module_uid = load_module(emuenv, mem, io, module_path, nullptr, !is_shared, is_shared ? 0x8000u : 0u, is_shared);

        if (loaded_module_uid < 0) {
            rollback();
            return false;
        }
        if (std::ranges::find(loaded_uids, loaded_module_uid) != loaded_uids.end())
            continue;
        loaded_uids.push_back(loaded_module_uid);
        const auto module = find_loaded_module_by_id(emuenv.kernel, mem, loaded_module_uid);
        if (!module) {
            LOG_ERROR("Loaded internal system module {} is not registered", loaded_module_uid);
            rollback();
            return false;
        }
        const ModuleStatus status = start_module(emuenv, *module, args, argp);
        if (!status || *status != SCE_KERNEL_START_SUCCESS) {
            rollback();
            return false;
        }
        if (*status == SCE_KERNEL_START_SUCCESS)
            started_uids.push_back(loaded_module_uid);
        if (retcode)
            *retcode = static_cast<int>(*status);
    }
    {
        const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
        emuenv.kernel.loaded_internal_sysmodules[&mem].push_back(module_id);
    }
    return true;
}

void init_libraries(EmuEnvState &emuenv) {
#define LIBRARY(name) import_library_init_##name(emuenv);
#include <modules/library_init_list.inc>
#undef LIBRARY
}

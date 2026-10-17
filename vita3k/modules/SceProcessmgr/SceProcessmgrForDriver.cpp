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

#include "kernel/state.h"

#include "../SceSysmem/SceSysmem.h"
#include "../SceSysmem/secondary_memblock.h"

#include <appmgr/functions.h>
#include <cpu/state.h>
#include <kernel/load_self.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/self_auth_info.h>
#include <util/tracy.h>

#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

TRACY_MODULE_NAME(SceProcessmgrForDriver)

namespace {

struct ProcessmgrLibcOps {
    SceSize size;
    std::array<Address, 8> callbacks;
};

static_assert(sizeof(ProcessmgrLibcOps) == 0x24);

struct ProcessmgrLibcOpsState {
    std::mutex mutex;
    ProcessmgrLibcOps ops{};
    bool initialized = false;
};

struct BudgetMemoryUsage {
    uint64_t main = 0;
    uint64_t cdram = 0;
    uint64_t phycont = 0;
};

constexpr size_t budget_part_main = SCE_KERNEL_BUDGET_PART_MAIN;
constexpr size_t budget_part_phycont = SCE_KERNEL_BUDGET_PART_PHYCONT;
constexpr size_t budget_part_cdram = SCE_KERNEL_BUDGET_PART_CDRAM;

static std::optional<BudgetMemoryUsage> budget_memory_usage(EmuEnvState &emuenv, MemState &mem) {
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const auto state = emuenv.kernel.obj_store.get<SysmemState>();
        if (!state)
            return std::nullopt;
        const std::lock_guard lock(state->mutex);
        return BudgetMemoryUsage{
            state->part_used[static_cast<size_t>(PhyMemPart::Game)] + state->part_used[static_cast<size_t>(PhyMemPart::GameCDialog)],
            state->part_used[static_cast<size_t>(PhyMemPart::GameCdram)],
            state->part_used[static_cast<size_t>(PhyMemPart::PhyCont)]
        };
    }

    const auto state = emuenv.kernel.secondary_memblocks(mem, {});
    if (!state)
        return BudgetMemoryUsage{};

    const std::lock_guard lock(state->mutex);
    return BudgetMemoryUsage{ state->allocated_user, state->allocated_cdram, state->allocated_phycont };
}

static std::optional<uint64_t> budget_main_size(EmuEnvState &emuenv, MemState &mem) {
    if (!emuenv.kernel.is_primary_address_space(mem))
        return MiB(256);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    if (!state)
        return std::nullopt;
    const std::lock_guard lock(state->mutex);
    return state->game_size;
}

static void set_budget_part(SceKernelBudgetInfo &info, size_t index, uint64_t size, uint64_t allocated) {
    if (!size)
        return;
    auto &part = info.part[index];
    part.psize = static_cast<SceSize>(size);
    const uint64_t free_size = allocated >= size ? 0 : size - allocated;
    part.freeSize = static_cast<SceSize>(free_size);
    part.freeUnitCount = static_cast<SceUInt32>(free_size / MiB(1));
    ++info.count;
}

} // namespace

EXPORT(int, ksceKernelCreateProcessLocalStorage, Ptr<const char> name, SceSize size) {
    TRACY_FUNC(ksceKernelCreateProcessLocalStorage, name, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    std::string copied_name;
    if (!secondary_block_name(mem, name.address(), copied_name))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    Address native_register = 0;
    bool native_processmgr_loaded = false;
    {
        const std::lock_guard lock(emuenv.kernel.mutex);
        for (const auto &[_, module] : emuenv.kernel.loaded_modules) {
            if (!module || module->address_space != &mem || std::strcmp(module->info.module_name, "SceProcessmgr") != 0)
                continue;
            native_processmgr_loaded = true;
            native_register = find_module_export(mem, *module, 0x3801D7D6);
            break;
        }
    }
    if (native_processmgr_loaded && !native_register) {
        LOG_ERROR("{}: loaded Processmgr does not export native KPLS registration", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto default_main_size = budget_main_size(emuenv, caller->cpu->mem);
    if (!default_main_size) {
        LOG_ERROR("{}: Sysmem state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (native_register) {
        const auto native_result = caller->call_guest(native_register, { name.address(), static_cast<uint32_t>(size) });
        if (!native_result) {
            LOG_ERROR("{}: native Processmgr KPLS registration did not return", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        const SceInt32 native_key = static_cast<SceInt32>(*native_result);
        if (native_key < 0)
            return native_key;

        const std::lock_guard lock(emuenv.kernel.mutex);
        const auto key = emuenv.kernel.process_local_storage.register_key_at(mem, static_cast<uint32_t>(native_key), size, std::move(copied_name));
        if (!key) {
            LOG_ERROR("{}: native Processmgr registered KPLS key {}, but the HLE registry could not mirror it", export_name, native_key);
            return RET_ERROR(SCE_KERNEL_ERROR_PLS_FULL);
        }
        LOG_TRACE("{}: mirrored native process-local storage key {} with size {}", export_name, *key, size);
        return native_key;
    }

    const std::lock_guard lock(emuenv.kernel.mutex);
    const auto key = emuenv.kernel.process_local_storage.register_key(mem, size, std::move(copied_name));
    if (!key)
        return RET_ERROR(SCE_KERNEL_ERROR_PLS_FULL);
    LOG_TRACE("{}: registered process-local storage key {} with size {}", export_name, *key, size);
    return static_cast<int>(*key);
}

EXPORT(int, ksceKernelGetProcessInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessLocalStorageAddr) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessLocalStorageAddrForPid, SceUID pid, int key, Ptr<Ptr<void>> out_addr, int create_if_doesnt_exist) {
    TRACY_FUNC(ksceKernelGetProcessLocalStorageAddrForPid, pid, key, out_addr, create_if_doesnt_exist);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &caller_mem = caller->cpu->mem;
    if (key < 0 || key >= 0x20)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const GuestMemoryRange range{ out_addr.address(), sizeof(Address) };
    const uint64_t pin = out_addr ? pin_guest_memory(caller_mem, std::span(&range, 1)) : 0;
    if (!pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const auto caller_identity = emuenv.kernel.get_process_identity(caller_mem);
    MemState *target_mem = (pid == 0 || (caller_identity && caller_identity->pid == pid))
        ? &caller_mem
        : find_process_mem_by_pid(emuenv, pid);
    if (key == 2) {
        const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
        const auto target_identity = target_mem ? emuenv.kernel.get_process_identity(*target_mem) : std::nullopt;
        LOG_TRACE("{}: KPLS key 2 lookup for PID {} from process {}, target process {}, target found {}, create {}",
            export_name, pid, caller_pid.value_or(0), target_identity ? target_identity->pid : 0,
            target_mem != nullptr, create_if_doesnt_exist);
    }
    if (!target_mem) {
        unpin_guest_memory(caller_mem, pin);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    }

    Address address = 0;
    ProcessLocalStorage::LookupResult result;
    {
        const std::lock_guard lock(emuenv.kernel.mutex);
        result = emuenv.kernel.process_local_storage.get_or_create(*target_mem, static_cast<uint32_t>(key), create_if_doesnt_exist != 0, address);
    }
    if (result != ProcessLocalStorage::LookupResult::success) {
        unpin_guest_memory(caller_mem, pin);
        return RET_ERROR(result == ProcessLocalStorage::LookupResult::no_memory
                ? SCE_KERNEL_ERROR_NO_MEMORY
                : SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    for (size_t i = 0; i < sizeof(address); ++i)
        *Ptr<uint8_t>(out_addr.address() + static_cast<Address>(i)).get(caller_mem) = static_cast<uint8_t>(address >> (i * 8));
    unpin_guest_memory(caller_mem, pin);
    return 0;
}

EXPORT(int, ksceKernelGetProcessStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessTimeCore) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessTimeLowCore) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetProcessTimeWideCore) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetRemoteProcessTime) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelIsCDialogAvailable) {
    return 1;
}

EXPORT(int, ksceKernelIsGameBudget) {
    TRACY_FUNC(ksceKernelIsGameBudget);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return 0;
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    return identity && identity->budget_id == SCE_KERNEL_GAME_BUDGET_UID;
}

EXPORT(SceInt32, ksceKernelGetBudgetInfo, SceUID budget_id, Ptr<SceKernelBudgetInfo> info_ptr) {
    TRACY_FUNC(ksceKernelGetBudgetInfo, budget_id, info_ptr);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!info_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    auto *info = info_ptr.get(caller->cpu->mem);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (info->size != sizeof(*info))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT_SIZE);

    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    enum class BudgetKind { game,
        shell,
        mini };
    BudgetKind kind;
    if (budget_id == 0) {
        if (!identity)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PROCESS_TYPE);
        if (identity->budget_type == ProcessBudgetType::system)
            kind = BudgetKind::shell;
        else if (identity->budget_type == ProcessBudgetType::mini)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PROCESS_TYPE);
        else if (identity->budget_type == ProcessBudgetType::game)
            kind = BudgetKind::game;
        else
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PROCESS_TYPE);
    } else if (budget_id == SCE_KERNEL_GAME_BUDGET_ALIAS || budget_id == SCE_KERNEL_GAME_BUDGET_UID) {
        kind = BudgetKind::game;
    } else if (budget_id == SCE_KERNEL_SHELL_BUDGET_ALIAS || budget_id == SCE_KERNEL_SHELL_BUDGET_UID) {
        kind = BudgetKind::shell;
    } else if (identity && budget_id == identity->budget_id && identity->budget_type == ProcessBudgetType::mini) {
        kind = BudgetKind::mini;
    } else {
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_BUDGET_ID);
    }

    const auto usage = budget_memory_usage(emuenv, caller->cpu->mem);
    if (!usage) {
        LOG_ERROR("{}: Sysmem state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto default_main_size = budget_main_size(emuenv, caller->cpu->mem);
    if (!default_main_size) {
        LOG_ERROR("{}: Sysmem state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    SceKernelBudgetInfo result{};
    result.size = sizeof(result);
    // Vita3K does not model physical base addresses, so each pbase remains zero.
    if (kind == BudgetKind::mini) {
        const auto &self = identity->self_eboot_param;
        const uint64_t main_size = self && self->app_mem_size_kb ? static_cast<uint64_t>(self->app_mem_size_kb) * 1024 : *default_main_size;
        const uint64_t phycont_size = self ? static_cast<uint64_t>(self->phcont_mem_size_kb) * 1024 : 0;
        set_budget_part(result, budget_part_main, main_size, usage->main);
        set_budget_part(result, budget_part_phycont, phycont_size, usage->phycont);
    } else {
        set_budget_part(result, budget_part_main, *default_main_size, usage->main);
        if (kind == BudgetKind::game)
            set_budget_part(result, budget_part_phycont, MiB(26), usage->phycont);
        set_budget_part(result, budget_part_cdram, MiB(112), usage->cdram);
    }
    *info = result;
    return SCE_KERNEL_OK;
}

// kubridge-required stubs
EXPORT(SceUID, ksceKernelAllocRemoteProcessHeap, SceUID pid, uint32_t size, Ptr<void> opt) {
    TRACY_FUNC(ksceKernelAllocRemoteProcessHeap, pid, size, opt);
    STUBBED("ksceKernelAllocRemoteProcessHeap");
    return emuenv.kernel.get_next_uid();
}

EXPORT(int, ksceKernelFreeRemoteProcessHeap, SceUID pid, Ptr<void> ptr) {
    TRACY_FUNC(ksceKernelFreeRemoteProcessHeap, pid, ptr);
    STUBBED("ksceKernelFreeRemoteProcessHeap");
    return 0;
}

EXPORT(int, SceProcessmgrForDriver_4140D633, Ptr<const ProcessmgrLibcOps> ops) {
    TRACY_FUNC(SceProcessmgrForDriver_4140D633, ops);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    ProcessmgrLibcOps copied_ops{};
    MemState &mem = caller->cpu->mem;
    if (!ops || !read_guest_memory(mem, ops.address(), &copied_ops, sizeof(copied_ops)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (copied_ops.size < sizeof(copied_ops))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);

    ObjectStore *store = emuenv.kernel.get_process_object_store(mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = store->get_or_create<ProcessmgrLibcOpsState>();
    const std::lock_guard lock(state->mutex);
    if (!state->initialized) {
        state->ops = copied_ops;
        state->initialized = true;
    }
    return 0;
}

EXPORT(int, SceProcessmgrForDriver_5E882B60, Ptr<void> callback) {
    TRACY_FUNC(SceProcessmgrForDriver_5E882B60, callback);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    emuenv.kernel.set_process_delete_callback(caller->cpu->mem, callback.address());
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetProcessSelfAuthInfo, SceUID pid, Ptr<SceSelfAuthInfo> auth_info) {
    TRACY_FUNC(sceKernelGetProcessSelfAuthInfo, pid, auth_info);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (pid == 0) {
        const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
        if (!identity)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
        pid = identity->pid;
    }

    const auto info = emuenv.kernel.get_process_self_auth_info(pid);
    if (!info) {
        LOG_ERROR("{}: no self-authentication info for PID {}", export_name, pid);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
    }

    auto output = auth_info.get(caller->cpu->mem);
    if (!output)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    *output = *info;
    return SCE_KERNEL_OK;
}

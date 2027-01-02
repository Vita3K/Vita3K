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

#include "../SceKernelThreadMgr/SceThreadmgr.h"
#include "SceSysmemForDriver.h"
#include "SceSysrootForKernel.h"
#include <cpu/state.h>
#include <emuenv/state.h>
#include <kernel/kernel_object.h>
#include <kernel/proc_event_handler.h>
#include <kernel/sysmem_state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/tracy.h>

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

TRACY_MODULE_NAME(SceProcEventForDriver);

struct SceProcEventInvokeParam1 {
    SceSize size; // SceProcEventInvokeParam1 struct size : 0x10
    int unk_0x04;
    int unk_0x08;
    int unk_0x0C;
};
static_assert(sizeof(SceProcEventInvokeParam1) == 0x10, "Size of SceProcEventInvokeParam1 should be 0x10");

struct SceProcEventInvokeParam2 {
    SceSize size; // SceProcEventInvokeParam2 struct size : 0x14
    SceUID pid;
    int unk_0x08;
    int unk_0x0C;
    int unk_0x10;
};
static_assert(sizeof(SceProcEventInvokeParam2) == 0x14, "Size of SceProcEventInvokeParam2 should be 0x14");

struct SceProcEventHandler {
    SceSize size; // SceProcEventHandler struct size : 0x1C
    Ptr<void> create; // int (* create)(SceUID pid, SceProcEventInvokeParam2 *a2, int a3);
    Ptr<void> exit; // int (* exit)(SceUID pid, SceProcEventInvokeParam1 *a2, int a3); // current process exit
    Ptr<void> kill; // int (* kill)(SceUID pid, SceProcEventInvokeParam1 *a2, int a3); // by SceShell
    Ptr<void> stop; // int (* stop)(SceUID pid, int event_type, SceProcEventInvokeParam1 *a3, int a4);
    Ptr<void> start; // int (* start)(SceUID pid, int event_type, SceProcEventInvokeParam1 *a3, int a4);
    Ptr<void> switch_process; // int (* switch_process)(int event_id, int event_type, SceProcEventInvokeParam2 *a3, int a4); // switch display frame?
};
static_assert(sizeof(SceProcEventHandler) == 0x1C, "Size of SceProcEventHandler should be 0x1C");

namespace {

struct ProcEventHandlerSnapshot {
    SceUID uid;
    std::array<Address, 6> callbacks;
    uint32_t argument;
};

bool copy_guest_name(MemState &mem, Ptr<const char> name, std::string &copied_name) {
    if (!name)
        return false;

    copied_name.reserve(SCE_UID_NAMELEN);
    for (size_t i = 0; i < SCE_UID_NAMELEN; ++i) {
        const uint64_t address = static_cast<uint64_t>(name.address()) + i;
        if (address > std::numeric_limits<Address>::max())
            return false;
        const GuestMemoryRange range{ static_cast<Address>(address), 1 };
        const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
        if (!pin)
            return false;
        const char ch = *Ptr<const char>(range.address).get(mem);
        unpin_guest_memory(mem, pin);
        if (!ch)
            return true;
        copied_name.push_back(ch);
    }
    return true;
}

bool copy_guest_handler(MemState &mem, Ptr<const SceProcEventHandler> handler, SceProcEventHandler &callbacks) {
    constexpr size_t base_size = sizeof(SceSize) + 5 * sizeof(Ptr<void>);
    if (!handler)
        return false;

    const GuestMemoryRange base_range{ handler.address(), base_size };
    const uint64_t base_pin = pin_guest_memory(mem, std::span(&base_range, 1));
    if (!base_pin)
        return false;
    auto *bytes = reinterpret_cast<uint8_t *>(&callbacks);
    for (size_t i = 0; i < base_size; ++i)
        bytes[i] = *Ptr<const uint8_t>(handler.address() + static_cast<Address>(i)).get(mem);
    unpin_guest_memory(mem, base_pin);

    if (callbacks.size == sizeof(SceProcEventHandler)) {
        const uint64_t switch_address = static_cast<uint64_t>(handler.address()) + base_size;
        if (switch_address > std::numeric_limits<Address>::max())
            return false;
        const GuestMemoryRange switch_range{ static_cast<Address>(switch_address), sizeof(Ptr<void>) };
        const uint64_t switch_pin = pin_guest_memory(mem, std::span(&switch_range, 1));
        if (!switch_pin)
            return false;
        for (size_t i = 0; i < sizeof(Ptr<void>); ++i)
            bytes[base_size + i] = *Ptr<const uint8_t>(switch_range.address + static_cast<Address>(i)).get(mem);
        unpin_guest_memory(mem, switch_pin);
    }
    return true;
}

SceInt32 write_failed_handler(MemState &mem, Ptr<SceUID> failed_handler, SceUID uid) {
    const GuestMemoryRange range{ failed_handler.address(), sizeof(SceUID) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    const auto value = static_cast<uint32_t>(uid);
    for (size_t i = 0; i < sizeof(value); ++i)
        *Ptr<uint8_t>(failed_handler.address() + static_cast<Address>(i)).get(mem) = static_cast<uint8_t>(value >> (i * 8));
    unpin_guest_memory(mem, pin);
    return SCE_KERNEL_OK;
}

} // namespace

SceInt32 invoke_proc_event_handlers(EmuEnvState &emuenv, const ThreadStatePtr &caller,
    uint32_t param1, int event_type, uint32_t param3, uint32_t param4,
    Ptr<SceUID> failed_handler, SceUID stop_at_handler) {
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    MemState &mem = caller->cpu->mem;

    std::vector<ProcEventHandlerSnapshot> handlers;
    emuenv.kernel.objects.for_each<ProcEventHandlerObject>([&](const ProcEventHandlerObject &handler) {
        if (handler.address_space != &mem)
            return;
        handlers.push_back({ handler.uid, handler.callbacks, handler.argument });
    });

    SceInt32 result = SCE_KERNEL_OK;
    for (const auto &handler : handlers) {
        if (handler.uid == stop_at_handler)
            break;

        size_t callback_index;
        switch (event_type) {
        case 1:
            callback_index = 0;
            break;
        case 2:
            callback_index = 1;
            break;
        case 3:
            callback_index = 2;
            break;
        case 4:
            callback_index = 3;
            break;
        case 5:
            callback_index = 4;
            break;
        default:
            callback_index = 5;
            break;
        }

        const Address callback = handler.callbacks[callback_index];
        if (!callback)
            continue;
        if (!is_valid_addr(mem, callback & ~Address{ 1 })) {
            LOG_ERROR("ksceKernelInvokeProcEventHandler: callback address {} for handler {} is not valid in the caller address space", log_hex(callback), handler.uid);
            result = SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        } else if (event_type >= 1 && event_type <= 3) {
            const auto callback_result = caller->call_guest(callback, { param1, param4, handler.argument });
            result = callback_result ? static_cast<SceInt32>(*callback_result) : SCE_KERNEL_ERROR_ERROR;
        } else if (event_type == 4 || event_type == 5) {
            const auto callback_result = caller->call_guest(callback, { param1, param3, param4, handler.argument });
            result = callback_result ? static_cast<SceInt32>(*callback_result) : SCE_KERNEL_ERROR_ERROR;
        } else {
            const auto callback_result = caller->call_guest(callback, { static_cast<uint32_t>(event_type), param3, param4, handler.argument });
            result = callback_result ? static_cast<SceInt32>(*callback_result) : SCE_KERNEL_ERROR_ERROR;
        }

        if (result < 0) {
            if (failed_handler) {
                const SceInt32 write_result = write_failed_handler(mem, failed_handler, handler.uid);
                if (write_result < 0)
                    return write_result;
            }
            break;
        }
    }
    return result;
}

static SceUID create_processmgr_heap(EmuEnvState &emuenv, SceUID thread_id, MemState &mem, const char *name, SceSize size, SceUInt32 attr) {
    const Address name_address = alloc(mem, std::strlen(name) + 1, "Processmgr heap name");
    if (!name_address)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    const Address opt_address = alloc(mem, sizeof(SceKernelHeapCreateOpt), "Processmgr heap options");
    if (!opt_address) {
        free(mem, name_address);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }

    auto *heap_name = Ptr<char>(name_address).get(mem);
    auto *heap_opt = Ptr<SceKernelHeapCreateOpt>(opt_address).get(mem);
    if (!heap_name || !heap_opt) {
        free(mem, opt_address);
        free(mem, name_address);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    std::memcpy(heap_name, name, std::strlen(name) + 1);
    *heap_opt = {};
    heap_opt->size = sizeof(SceKernelHeapCreateOpt);
    heap_opt->attr = attr;
    const SceUID heap = CALL_EXPORT(ksceKernelCreateHeap,
        Ptr<const char>(name_address), size, Ptr<const SceKernelHeapCreateOpt>(opt_address));
    free(mem, opt_address);
    free(mem, name_address);
    return heap;
}

static SceInt32 mirror_process_guid_to_primary(EmuEnvState &emuenv, MemState &process_mem, SceUID pid, Address process_object) {
    constexpr Address process_object_size = 0x4E0;
    constexpr Address process_class_offset = 0x04;
    constexpr Address process_heap_offset = 0x80;
    if (emuenv.kernel.is_primary_address_space(process_mem))
        return SCE_KERNEL_OK;

    MemState &primary_mem = emuenv.mem;
    const auto primary_identity = emuenv.kernel.get_process_identity(primary_mem);
    if (!primary_identity)
        return SCE_KERNEL_ERROR_INVALID_PID;
    ObjectStore *primary_store = emuenv.kernel.get_process_object_store(primary_mem);
    if (!primary_store)
        return SCE_KERNEL_ERROR_ERROR;
    const auto primary_registry = primary_store->get_or_create<SysmemGuidRegistryState>();

    std::array<uint8_t, process_object_size> object_copy{};
    if (!read_guest_memory(process_mem, process_object, object_copy.data(), object_copy.size()))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    const std::lock_guard lock(primary_registry->mutex);
    const auto primary_process = primary_registry->entries.find(primary_identity->pid);
    if (primary_process == primary_registry->entries.end() || !primary_process->second.class_address)
        return SCE_KERNEL_ERROR_INVALID_UID;
    const auto primary_heap = Ptr<SceUID>(primary_process->second.object + process_heap_offset).get(primary_mem);
    if (!primary_heap || *primary_heap <= 0)
        return SCE_KERNEL_ERROR_INVALID_UID;
    const Address primary_class = primary_process->second.class_address;
    std::memcpy(object_copy.data() + process_class_offset, &primary_class, sizeof(primary_class));
    std::memcpy(object_copy.data() + process_heap_offset, &*primary_heap, sizeof(*primary_heap));

    const auto existing = primary_registry->entries.find(pid);
    Address mirror_address = 0;
    const bool created = existing == primary_registry->entries.end();
    if (created) {
        mirror_address = alloc(primary_mem, process_object_size, "SceProcessmgrSecondaryMirror");
        if (!mirror_address)
            return SCE_KERNEL_ERROR_NO_MEMORY;
    } else {
        if (existing->second.class_address != primary_class)
            return SCE_KERNEL_ERROR_INVALID_UID_CLASS;
        mirror_address = existing->second.object;
        if (!is_valid_addr_len(primary_mem, mirror_address, process_object_size))
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    if (!write_guest_memory(primary_mem, mirror_address, object_copy.data(), object_copy.size())) {
        if (created)
            free(primary_mem, mirror_address);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    if (created) {
        primary_registry->entries.emplace(pid, SysmemGuidEntry{ .object = mirror_address, .class_address = primary_class });
        LOG_INFO("Mirrored secondary Processmgr process object for PID {} at {} into primary address space using heap {}",
            pid, log_hex(mirror_address), log_hex(*primary_heap));
    }
    return SCE_KERNEL_OK;
}

static SceInt32 mirror_primary_process_guid_to_secondary(EmuEnvState &emuenv, MemState &process_mem, SceUID pid, Address process_object) {
    constexpr Address process_object_size = 0x4E0;
    constexpr Address process_class_offset = 0x04;
    constexpr Address process_heap_offset = 0x80;
    constexpr Address process_kpls_heap_offset = 0x84;
    constexpr Address process_cdialog_heap_offset = 0x88;
    if (emuenv.kernel.is_primary_address_space(process_mem))
        return SCE_KERNEL_OK;

    MemState &primary_mem = emuenv.mem;
    const auto primary_identity = emuenv.kernel.get_process_identity(primary_mem);
    const auto process_identity = emuenv.kernel.get_process_identity(process_mem);
    if (!primary_identity || !process_identity || process_identity->pid != pid)
        return SCE_KERNEL_ERROR_INVALID_PID;

    ObjectStore *primary_store = emuenv.kernel.get_process_object_store(primary_mem);
    ObjectStore *process_store = emuenv.kernel.get_process_object_store(process_mem);
    if (!primary_store || !process_store)
        return SCE_KERNEL_ERROR_ERROR;
    const auto primary_registry = primary_store->get_or_create<SysmemGuidRegistryState>();
    const auto process_registry = process_store->get_or_create<SysmemGuidRegistryState>();

    std::array<uint8_t, process_object_size> object_copy{};
    {
        const std::lock_guard lock(primary_registry->mutex);
        const auto primary_process = primary_registry->entries.find(primary_identity->pid);
        if (primary_process == primary_registry->entries.end() || !primary_process->second.class_address)
            return SCE_KERNEL_ERROR_INVALID_UID;
        if (!is_valid_addr_len(primary_mem, primary_process->second.object, process_object_size)
            || !read_guest_memory(primary_mem, primary_process->second.object, object_copy.data(), object_copy.size()))
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    const auto class_address = Ptr<Address>(process_object + process_class_offset).get(process_mem);
    const auto process_heap = Ptr<SceUID>(process_object + process_heap_offset).get(process_mem);
    const auto process_kpls_heap = Ptr<SceUID>(process_object + process_kpls_heap_offset).get(process_mem);
    const auto process_cdialog_heap = Ptr<SceUID>(process_object + process_cdialog_heap_offset).get(process_mem);
    if (!class_address || !*class_address || !process_heap || !process_kpls_heap || !process_cdialog_heap)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    std::memcpy(object_copy.data() + process_class_offset, &*class_address, sizeof(*class_address));
    std::memcpy(object_copy.data() + process_heap_offset, &*process_heap, sizeof(*process_heap));
    std::memcpy(object_copy.data() + process_kpls_heap_offset, &*process_kpls_heap, sizeof(*process_kpls_heap));
    std::memcpy(object_copy.data() + process_cdialog_heap_offset, &*process_cdialog_heap, sizeof(*process_cdialog_heap));

    Address mirror_address = 0;
    {
        const std::lock_guard lock(process_registry->mutex);
        const auto existing = process_registry->entries.find(primary_identity->pid);
        if (existing != process_registry->entries.end()) {
            if (existing->second.class_address != *class_address)
                return SCE_KERNEL_ERROR_INVALID_UID_CLASS;
            mirror_address = existing->second.object;
            if (!is_valid_addr_len(process_mem, mirror_address, process_object_size)
                || !write_guest_memory(process_mem, mirror_address, object_copy.data(), object_copy.size()))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            return SCE_KERNEL_OK;
        }
    }

    mirror_address = alloc(process_mem, process_object_size, "SceProcessmgrPrimaryMirror");
    if (!mirror_address)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    if (!write_guest_memory(process_mem, mirror_address, object_copy.data(), object_copy.size())) {
        free(process_mem, mirror_address);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    {
        const std::lock_guard lock(process_registry->mutex);
        if (!process_registry->entries.emplace(primary_identity->pid, SysmemGuidEntry{
                                                                          .object = mirror_address,
                                                                          .class_address = *class_address,
                                                                      })
                .second) {
            free(process_mem, mirror_address);
            return SCE_KERNEL_ERROR_INVALID_UID;
        }
    }
    LOG_INFO("Mirrored primary Processmgr process object for PID {} at {} into secondary address space using heap {}",
        primary_identity->pid, log_hex(mirror_address), log_hex(*process_heap));
    return SCE_KERNEL_OK;
}

SceInt32 register_process_guid(EmuEnvState &emuenv, ThreadState &main_thread, SceUID pid, SceUID thread_id, bool primary) {
    constexpr Address process_object_size = 0x4E0;
    constexpr Address process_class_offset = 0x04;
    constexpr Address process_heap_offset = 0x80;
    constexpr Address process_status_offset = 0x3C;
    constexpr Address process_type_offset = 0x40;
    constexpr Address process_pid_offset = 0x64;
    constexpr Address process_kpls_heap_offset = 0x84;
    constexpr Address process_cdialog_heap_offset = 0x88;
    constexpr Address process_event_sema_offset = 0x1C;
    constexpr SceSize process_heap_size = 0x7F000;
    constexpr SceSize process_kpls_heap_size = 0x40000;
    constexpr SceSize process_cdialog_heap_size = 0x1000;
    constexpr SceUInt32 process_state_running = 2;
    constexpr SceUInt32 process_type_mini = 0x02000000;
    constexpr SceUInt32 process_type_game = 0x01000000;
    constexpr SceUInt32 process_type_system = 0x04000000;
    constexpr SceUInt32 process_type_kernel = 0x05000000;

    MemState &mem = main_thread.cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem) != primary || pid <= 0)
        return SCE_KERNEL_ERROR_INVALID_UID;
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity || identity->pid != pid)
        return SCE_KERNEL_ERROR_INVALID_UID;

    const Ptr<void> kernel_process = emuenv.kernel.get_threadmgr_process_object(mem);
    if (!kernel_process || !is_valid_addr_len(mem, kernel_process.address(), process_object_size))
        return SCE_KERNEL_ERROR_INVALID_UID;
    const auto class_address = Ptr<Address>(kernel_process.address() + process_class_offset).get(mem);
    const auto existing_kpls_heap = Ptr<SceUID>(kernel_process.address() + process_kpls_heap_offset).get(mem);
    if (!class_address || !*class_address || !existing_kpls_heap || (primary && *existing_kpls_heap <= 0))
        return SCE_KERNEL_ERROR_INVALID_UID;

    const SceUInt32 process_type = primary ? process_type_system : [&] {
        switch (identity->budget_type) {
        case ProcessBudgetType::mini: return process_type_mini;
        case ProcessBudgetType::game: return process_type_game;
        case ProcessBudgetType::system: return process_type_system;
        case ProcessBudgetType::kernel: return process_type_kernel;
        }
        return process_type_game;
    }();

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return SCE_KERNEL_ERROR_ERROR;
    const auto registry = process_store->get_or_create<SysmemGuidRegistryState>();
    {
        const std::lock_guard lock(registry->mutex);
        const auto existing = registry->entries.find(pid);
        if (existing != registry->entries.end()) {
            if (existing->second.class_address != *class_address)
                return SCE_KERNEL_ERROR_INVALID_UID_CLASS;
            if (!is_valid_addr_len(mem, existing->second.object, process_object_size))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            const auto existing_pid = Ptr<SceUID>(existing->second.object + process_pid_offset).get(mem);
            const auto existing_heap = Ptr<SceUID>(existing->second.object + process_kpls_heap_offset).get(mem);
            if (!existing_pid || *existing_pid != pid || !existing_heap || *existing_heap <= 0)
                return SCE_KERNEL_ERROR_INVALID_UID;
            if (!primary) {
                const SceInt32 mirror_result = mirror_process_guid_to_primary(emuenv, mem, pid, existing->second.object);
                if (mirror_result < 0)
                    return mirror_result;
            }
            return emuenv.kernel.set_threadmgr_process_object(mem, Ptr<void>(existing->second.object))
                ? SCE_KERNEL_OK
                : SCE_KERNEL_ERROR_NO_MEMORY;
        }
    }

    const Address object_address = alloc(mem, process_object_size, primary ? "SceProcessmgrPrimaryProcess" : "SceProcessmgrSecondaryProcess");
    if (!object_address)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    auto *object = Ptr<uint8_t>(object_address).get(mem);
    if (!object)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    std::memset(object, 0, process_object_size);

    const char *process_heap_name = primary ? "SceProcessmgrPrimary" : "SceProcessmgrSecondary";
    const SceUID process_heap = create_processmgr_heap(emuenv, thread_id, mem, process_heap_name, process_heap_size, SCE_KERNEL_HEAP_ATTR_HAS_AUTO_EXTEND);
    if (process_heap < 0) {
        free(mem, object_address);
        return process_heap;
    }
    const SceUID process_kpls_heap = primary
        ? *existing_kpls_heap
        : create_processmgr_heap(emuenv, thread_id, mem, "SceProcessmgrKPLS", process_kpls_heap_size, 0);
    if (process_kpls_heap < 0) {
        CALL_EXPORT(ksceKernelDeleteHeap, process_heap);
        free(mem, object_address);
        return process_kpls_heap;
    }
    const SceUID process_cdialog_heap = create_processmgr_heap(emuenv, thread_id, mem, "SceProcessmgrCDialog", process_cdialog_heap_size, SCE_KERNEL_HEAP_ATTR_HAS_AUTO_EXTEND);
    if (process_cdialog_heap < 0) {
        if (!primary)
            CALL_EXPORT(ksceKernelDeleteHeap, process_kpls_heap);
        CALL_EXPORT(ksceKernelDeleteHeap, process_heap);
        free(mem, object_address);
        return process_cdialog_heap;
    }

    *Ptr<SceUID>(object_address + process_heap_offset).get(mem) = process_heap;
    *Ptr<Address>(object_address + process_class_offset).get(mem) = *class_address;
    *Ptr<SceUInt32>(object_address + process_status_offset).get(mem) = process_state_running;
    *Ptr<SceUInt32>(object_address + process_type_offset).get(mem) = process_type;
    *Ptr<SceUID>(object_address + process_pid_offset).get(mem) = pid;
    *Ptr<SceUID>(object_address + process_kpls_heap_offset).get(mem) = process_kpls_heap;
    *Ptr<SceUID>(object_address + process_cdialog_heap_offset).get(mem) = process_cdialog_heap;
    auto *event_sema = Ptr<SceUID>(object_address + process_event_sema_offset).get(mem);
    if (!event_sema) {
        CALL_EXPORT(ksceKernelDeleteHeap, process_cdialog_heap);
        if (!primary)
            CALL_EXPORT(ksceKernelDeleteHeap, process_kpls_heap);
        CALL_EXPORT(ksceKernelDeleteHeap, process_heap);
        free(mem, object_address);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    *event_sema = -1;

    bool registered = false;
    {
        const std::lock_guard lock(registry->mutex);
        registered = registry->entries.emplace(pid, SysmemGuidEntry{
                                                        .object = object_address,
                                                        .class_address = *class_address,
                                                    })
                         .second;
    }
    if (!registered) {
        CALL_EXPORT(ksceKernelDeleteHeap, process_cdialog_heap);
        if (!primary)
            CALL_EXPORT(ksceKernelDeleteHeap, process_kpls_heap);
        CALL_EXPORT(ksceKernelDeleteHeap, process_heap);
        free(mem, object_address);
        LOG_ERROR("Cannot register Processmgr object for PID {}: GUID already exists", pid);
        return SCE_KERNEL_ERROR_INVALID_UID;
    }
    const SceInt32 threadmgr_result = CALL_EXPORT(sceKernelThreadMgrProcessCreate, Ptr<void>(object_address));
    if (threadmgr_result < 0) {
        LOG_ERROR("Failed to initialize ThreadMgr resources for {} process PID {} at {}: {}",
            primary ? "primary" : "secondary",
            pid, log_hex(object_address), log_hex(threadmgr_result));
        return threadmgr_result;
    }
    if (!primary) {
        const SceInt32 primary_mirror_result = mirror_primary_process_guid_to_secondary(emuenv, mem, pid, object_address);
        if (primary_mirror_result < 0) {
            LOG_ERROR("Failed to mirror primary Processmgr process object into secondary PID {}: {}",
                pid, log_hex(primary_mirror_result));
            return primary_mirror_result;
        }
        const SceInt32 mirror_result = mirror_process_guid_to_primary(emuenv, mem, pid, object_address);
        if (mirror_result < 0) {
            LOG_ERROR("Failed to mirror secondary Processmgr process object for PID {} into the primary address space: {}",
                pid, log_hex(mirror_result));
            return mirror_result;
        }
    }

    LOG_INFO("Registered {} Processmgr process object for PID {} at {} using heap {} and KPLS heap {} (bootstrap thread {})",
        primary ? "primary" : "secondary", pid, log_hex(object_address), log_hex(process_heap), log_hex(process_kpls_heap), main_thread.id);
    return SCE_KERNEL_OK;
}

void schedule_proc_event_create_callback(EmuEnvState &emuenv, const ThreadStatePtr &main_thread, SceUID pid) {
    if (!main_thread) {
        LOG_ERROR("Cannot schedule process-create callbacks for PID {} without its main thread", pid);
        return;
    }
    main_thread->set_startup_callback([&emuenv, pid](ThreadState &caller) {
        const SceUID thread_id = caller.id;
        const bool primary = emuenv.kernel.is_primary_address_space(caller.cpu->mem);
        const SceInt32 register_result = register_process_guid(emuenv, caller, pid, thread_id, primary);
        if (register_result < 0)
            LOG_ERROR("Could not register {} Processmgr process object for PID {}: {}",
                primary ? "primary" : "secondary", pid, log_hex(register_result));

        const SceInt32 result = invoke_proc_event_handlers(emuenv, ThreadStateRef::from(caller),
            static_cast<uint32_t>(pid), 1, 0, 0);
        if (result < 0)
            LOG_ERROR("Process-create callbacks for PID {} failed: {}", pid, log_hex(result));
    });
}

EXPORT(int, ksceKernelRegisterProcEventHandler, Ptr<const char> name, Ptr<const SceProcEventHandler> handler, Ptr<void> a3) {
    TRACY_FUNC(ksceKernelRegisterProcEventHandler, name, handler, a3);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;

    std::string copied_name;
    if (!copy_guest_name(mem, name, copied_name))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceProcEventHandler callbacks{};
    if (!copy_guest_handler(mem, handler, callbacks))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    auto registered = Ref<ProcEventHandlerObject>::make(copied_name, mem,
        std::array<Address, 6>{
            callbacks.create.address(),
            callbacks.exit.address(),
            callbacks.kill.address(),
            callbacks.stop.address(),
            callbacks.start.address(),
            callbacks.switch_process.address(),
        },
        a3.address());
    const SceUID handler_uid = emuenv.kernel.objects.add(std::move(registered), emuenv.kernel.get_next_uid());
    if (copied_name == "SceSysmodule") {
        if (handler_uid < 0)
            LOG_ERROR("Failed to register SceSysmodule process event handler: {}", handler_uid);
        else
            LOG_INFO("Registered SceSysmodule process event handler {} with create callback {}", handler_uid, log_hex(callbacks.create.address()));
    }
    return handler_uid;
}

EXPORT(int, ksceKernelUnregisterProcEventHandler, SceUID handler_uid, int unknown) {
    TRACY_FUNC(ksceKernelUnregisterProcEventHandler, handler_uid, unknown);
    if (!emuenv.kernel.objects.remove<ProcEventHandlerObject>(handler_uid, thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_UID);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelInvokeProcEventHandler, uint32_t param1, int event_type, uint32_t param3, uint32_t param4, Ptr<SceUID> failed_handler, SceUID stop_at_handler) {
    TRACY_FUNC(ksceKernelInvokeProcEventHandler, param1, event_type, param3, param4, failed_handler, stop_at_handler);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    return invoke_proc_event_handlers(emuenv, caller, param1, event_type, param3, param4, failed_handler, stop_at_handler);
}

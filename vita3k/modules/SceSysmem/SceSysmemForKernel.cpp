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

#include <kernel/memory.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <kernel/sysmem_state.h>
#include <mem/functions.h>
#include <module/module.h>

static bool is_valid_sysmem_guid(SceUID guid) {
    return guid >= 0 && (guid & 1) && !(guid & 0x40000000);
}

static std::shared_ptr<SysmemGuidRegistryState> get_process_guid_state(EmuEnvState &emuenv, MemState &mem) {
    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    return process_store ? process_store->get_or_create<SysmemGuidRegistryState>() : nullptr;
}

static Address create_physical_part_descriptor(MemState &mem, const char *name) {
    constexpr SceSize descriptor_size = 0xAC;
    const Address address = alloc(mem, descriptor_size, name);
    if (!address)
        return 0;

    const std::array<std::uint8_t, descriptor_size> descriptor{};
    if (!write_guest_memory(mem, address, descriptor.data(), descriptor.size())) {
        free(mem, address);
        return 0;
    }
    return address;
}

EXPORT(int, SceSysmemForKernel_02DAD732) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const std::lock_guard lock(state->mutex);
    if (state->kernel_physical_part)
        return SCE_KERNEL_OK;

    const Address address = create_physical_part_descriptor(caller->cpu->mem, "SceKernelPhyMemPart");
    if (!address) {
        LOG_ERROR("Failed to create Processmgr's kernel physical-partition descriptor");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    state->physical_parts.emplace(address, SysmemPhysicalPartEntry{});
    state->kernel_physical_part = address;
    LOG_TRACE("Created metadata-only kernel physical-partition descriptor at {}", log_hex(address));
    return SCE_KERNEL_OK;
}

EXPORT(Ptr<void>, SceSysmemForKernel_0164D817) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};

    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return {};
    const std::lock_guard lock(state->mutex);
    if (!state->kernel_physical_part) {
        LOG_ERROR("Kernel physical-partition descriptor was requested before initialization");
        return {};
    }
    return Ptr<void>(state->kernel_physical_part);
}

EXPORT(SceInt32, sceKernelGetPhyMemPartInfoCore, Ptr<void> part_ptr, Ptr<SceKernelPhyMemPartInfoCore> info_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!part_ptr || !info_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, info_ptr.address(), sizeof(SceKernelPhyMemPartInfoCore)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const std::lock_guard lock(state->mutex);
    if (!state->physical_parts.contains(part_ptr.address()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const SceKernelPhyMemPartInfoCore info{};
    if (!write_guest_memory(mem, info_ptr.address(), &info, sizeof(info)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    LOG_WARN_ONCE("sceKernelGetPhyMemPartInfoCore: physical ranges are not emulated; returning empty metadata");
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, CreatePhyMemPartByPbase, SceUInt32 arg0, SceUInt32 arg1, SceUInt32 arg2, SceUInt32 arg3, Ptr<Ptr<void>> out_part) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!out_part || !is_valid_addr_len(caller->cpu->mem, out_part.address(), sizeof(Address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    MemState &mem = caller->cpu->mem;
    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const Address address = create_physical_part_descriptor(mem, "SceProcessmgrPhyMemPart");
    if (!address) {
        LOG_ERROR("CreatePhyMemPartByPbase: failed to create a Processmgr metadata descriptor");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    const auto write_lock = std::lock_guard(state->mutex);
    state->physical_parts.emplace(address, SysmemPhysicalPartEntry{ .create_args = { arg0, arg1, arg2, arg3 } });
    if (!write_guest_memory(mem, out_part.address(), &address, sizeof(address))) {
        state->physical_parts.erase(address);
        free(mem, address);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    LOG_TRACE("CreatePhyMemPartByPbase: registered metadata descriptor {} for arguments {}, {}, {}, {}",
        log_hex(address), log_hex(arg0), log_hex(arg1), log_hex(arg2), log_hex(arg3));
    LOG_WARN_ONCE("CreatePhyMemPartByPbase: physical ranges are not allocated; AppMgr owns process budget selection");
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, SceSysmemForKernel_5EDDEEB5, SceUID guid, Ptr<const void> class_ptr, Ptr<const char> name_ptr, Ptr<void> object_ptr, SceUInt32 attributes) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_valid_sysmem_guid(guid))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (!class_ptr || !name_ptr || !object_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, class_ptr.address(), 0x2C)
        || !is_valid_addr_len(mem, name_ptr.address(), sizeof(char))
        || !is_valid_addr_len(mem, object_ptr.address(), sizeof(Address) * 2))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(state->mutex);
    const auto existing = state->entries.find(guid);
    if (existing != state->entries.end()) {
        if (existing->second.object == object_ptr.address()
            && existing->second.class_address == class_ptr.address()
            && existing->second.name == name_ptr.address()
            && existing->second.attributes == attributes)
            return SCE_KERNEL_OK;
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }

    const Address class_address = class_ptr.address();
    if (!write_guest_memory(mem, object_ptr.address() + sizeof(Address), &class_address, sizeof(class_address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    state->entries.emplace(guid, SysmemGuidEntry{
                                     .object = object_ptr.address(),
                                     .class_address = class_address,
                                     .name = name_ptr.address(),
                                     .attributes = attributes,
                                 });
    LOG_TRACE("SceSysmemForKernel_5EDDEEB5: registered GUID {} with object {} and attributes {}",
        log_hex(guid), log_hex(object_ptr.address()), log_hex(attributes));
    return SCE_KERNEL_OK;
}

EXPORT(Ptr<void>, SceSysmemForKernel_0B1B4ACA) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};
    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return {};
    const std::lock_guard lock(state->mutex);
    return Ptr<void>(state->tool_physical_part);
}

EXPORT(void, SceSysmemForKernel_3753C584, Ptr<void> part_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return;
    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return;
    const std::lock_guard lock(state->mutex);
    if (part_ptr && !state->physical_parts.contains(part_ptr.address())) {
        LOG_ERROR("SceSysmemForKernel_3753C584: unknown physical-partition descriptor {}", log_hex(part_ptr.address()));
        return;
    }
    state->game_physical_part = part_ptr.address();
}

EXPORT(SceInt32, sceKernelAddressSpaceSetPhyMemPart, SceUID address_space_uid, SceUInt32 index, Ptr<void> part_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (index >= std::tuple_size_v<decltype(SysmemGuestAddressSpaceObject::physical_memory_parts)>)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const std::lock_guard lock(state->mutex);
    auto address_space = state->entries.find(address_space_uid);
    if (address_space == state->entries.end() && address_space_uid == 0x10007) {
        if (!sysmem_get_or_create_kernel_address_space(mem, *state))
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        address_space = state->entries.find(address_space_uid);
    }
    if (address_space == state->entries.end() || !address_space->second.object)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (part_ptr && !state->physical_parts.contains(part_ptr.address()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    SysmemGuestAddressSpaceObject object{};
    if (!is_valid_addr_len(mem, address_space->second.object, sizeof(object))
        || !read_guest_memory(mem, address_space->second.object, &object, sizeof(object)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    object.physical_memory_parts[index] = part_ptr.address();
    if (!write_guest_memory(mem, address_space->second.object, &object, sizeof(object)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return SCE_KERNEL_OK;
}

EXPORT(Ptr<void>, SceSysmemForKernel_85571907, SceSize size) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !size)
        return {};
    const Address address = alloc(caller->cpu->mem, size, "SceSysmemKernelAlloc");
    if (!address)
        LOG_ERROR("SceSysmemForKernel_85571907: failed to allocate {} bytes", size);
    return Ptr<void>(address);
}

EXPORT(Ptr<void>, SceSysmemForKernel_FA6C098C, SceUID uid) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};
    if (!is_valid_sysmem_guid(uid))
        return {};

    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return {};
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(uid);
    if (entry == state->entries.end() || !entry->second.object) {
        LOG_WARN("SceSysmemForKernel_FA6C098C: GUID {} has no emulated object", log_hex(uid));
        return {};
    }
    return Ptr<void>(entry->second.object);
}

EXPORT(Ptr<void>, sceGUIDtoClass, SceUID uid) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !is_valid_sysmem_guid(uid))
        return {};

    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return {};
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(uid);
    if (entry == state->entries.end() || !entry->second.class_address)
        return {};
    return Ptr<void>(entry->second.class_address);
}

EXPORT(SceInt32, sceGUIDSet, SceUID guid, Ptr<const void> class_ptr, Ptr<const char> name_ptr, Ptr<void> object_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_valid_sysmem_guid(guid))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (!class_ptr || !object_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, class_ptr.address(), 0x2C)
        || !is_valid_addr_len(mem, object_ptr.address(), sizeof(Address) * 2)
        || (name_ptr && !is_valid_addr_len(mem, name_ptr.address(), sizeof(char))))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(state->mutex);
    const auto existing = state->entries.find(guid);
    if (existing == state->entries.end() && guid != 0x10005 && guid != 0x10013 && guid != 0x10015) {
        LOG_WARN("sceGUIDSet: GUID {} has no pre-registered entry", log_hex(guid));
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }

    const Address class_address = class_ptr.address();
    if (!write_guest_memory(mem, object_ptr.address() + sizeof(Address), &class_address, sizeof(class_address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SysmemGuidEntry &entry = state->entries[guid];
    entry.object = object_ptr.address();
    entry.class_address = class_address;
    entry.name = name_ptr.address();
    LOG_TRACE("sceGUIDSet: registered GUID {} with object {}", log_hex(guid), log_hex(entry.object));
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelAddressSpaceSetProcess, SceUID address_space_uid, SceUID process_uid) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_valid_sysmem_guid(address_space_uid) || !is_valid_sysmem_guid(process_uid))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    MemState &mem = caller->cpu->mem;
    const auto state = get_process_guid_state(emuenv, mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(state->mutex);
    const auto address_space = state->entries.find(address_space_uid);
    if (address_space == state->entries.end() || !address_space->second.object
        || state->entries.find(process_uid) == state->entries.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    constexpr Address process_id_offset = 0x14;
    if (!is_valid_addr_len(mem, address_space->second.object, process_id_offset + sizeof(SceUID)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!write_guest_memory(mem, address_space->second.object + process_id_offset, &process_uid, sizeof(process_uid)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    LOG_TRACE("sceKernelAddressSpaceSetProcess: address-space GUID {} assigned to process GUID {}",
        log_hex(address_space_uid), log_hex(process_uid));
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, SceSysmemForKernel_E8CC2166, SceUID guid, SceUInt32 visibility) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_valid_sysmem_guid(guid))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    const auto state = get_process_guid_state(emuenv, caller->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(guid);
    if (entry == state->entries.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    entry->second.visibility = visibility;
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelSysmemModuleStartAfterProcessmgr) {
    // Vita3K initializes SysmemState and the process address spaces outside the firmware's startup path.
    if (!emuenv.kernel.obj_store.get<SysmemState>()) {
        LOG_ERROR("Sysmem state is unavailable after Processmgr startup");
        return SCE_KERNEL_ERROR_ERROR;
    }
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        const auto identity = emuenv.kernel.get_process_identity(mem);
        if (!identity)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
        const SceInt32 result = register_process_guid(emuenv, *caller, identity->pid, thread_id, false);
        if (result < 0) {
            LOG_ERROR("Could not register secondary Processmgr process object before Sysmem startup for PID {}: {}",
                identity->pid, log_hex(result));
            return RET_ERROR(result);
        }
    }
    return SCE_KERNEL_OK;
}
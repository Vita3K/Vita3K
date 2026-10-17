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

#include "SceSysmemForDriver.h"
#include "SceSysmem.h"
#include "memblock_validation.h"
#include "secondary_memblock.h"
#include <kernel/sysmem_state.h>

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <util/log.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <util/tracy.h>

TRACY_MODULE_NAME(SceSysmemForDriver);

struct SceKernelPARange {
    Address addr;
    SceSize size;
};

static_assert(sizeof(SceKernelPARange) == 0x8);

struct UserMapRecord {
    Address source_address = 0;
    SceSize source_size = 0;
    Address mapped_base = 0;
    SceSize mapped_size = 0;
    SceSize offset = 0;
    Address backing_base = 0;
    uint64_t source_pin = 0;
    bool mapped_allocation = false;
    bool external_mapping = false;
};

struct UserMapState {
    std::mutex mutex;
    std::map<SceUID, UserMapRecord> mappings;
};

static SceInt32 cleanup_user_map(MemState &mem, const UserMapRecord &mapping, bool copy_back) {
    if (mapping.external_mapping) {
        if (copy_back && !copy_guest_memory(mem, mapping.source_address, mapping.backing_base + mapping.offset, mapping.source_size))
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

        auto *const backing = Ptr<uint8_t>(mapping.backing_base).get(mem);
        if (!backing || !remove_external_mapping(mem, backing, mapping.mapped_size))
            return SCE_KERNEL_ERROR_ERROR;
    }

    if (mapping.mapped_allocation)
        free(mem, mapping.mapped_base);
    if (mapping.backing_base)
        free(mem, mapping.backing_base);
    if (mapping.source_pin)
        unpin_guest_memory(mem, mapping.source_pin);
    return SCE_KERNEL_OK;
}

struct GuestUidClass {
    Address next;
    Address root;
    Address prev;
    Address name;
    Address uidclass;
    SceUInt32 attributes;
    SceUInt16 itemsize;
    SceUInt16 itemsize_aligned;
    SceUInt32 default_object_type;
    Address create_callback;
    Address destroy_callback;
    SceUInt32 magic;
};

static_assert(sizeof(GuestUidClass) == 0x2C);

struct SysmemUidClassState {
    std::mutex mutex;
    Address root_class = 0;
};

static bool read_uid_class(MemState &mem, Address address, GuestUidClass &class_data) {
    return is_valid_addr_len(mem, address, sizeof(class_data)) && read_guest_memory(mem, address, &class_data, sizeof(class_data));
}

static bool read_uid_class_name(MemState &mem, Address address, std::string &name) {
    if (!address)
        return false;

    name.clear();
    for (Address offset = 0; offset < 0x1F; ++offset) {
        char character = 0;
        if (!is_valid_addr_len(mem, address + offset, sizeof(character)) || !read_guest_memory(mem, address + offset, &character, sizeof(character)))
            return false;
        if (!character)
            return true;
        name.push_back(character);
    }
    return true;
}

static SceUInt32 aligned_uid_class_size(SceSize size) {
    if (size <= 4)
        return 4;
    if (size <= 8)
        return 8;
    if (size <= 0x10)
        return 0x10;
    return (size + 0x1F) & ~0x1Fu;
}

Address sysmem_get_or_create_kernel_address_space(MemState &mem, SysmemGuidRegistryState &state) {
    constexpr SceUID kernel_address_space_id = 0x10007;
    const auto existing = state.entries.find(kernel_address_space_id);
    if (existing != state.entries.end())
        return existing->second.object;

    SysmemGuestAddressSpaceObject address_space{};
    std::fill(address_space.partition_uids.begin(), address_space.partition_uids.end(), -1);
    address_space.user_iopa = -1;
    address_space.user_io_timer = -1;
    address_space.magic = 0x4D95AEEC;

    const Address object_address = alloc(mem, sizeof(address_space), "SceKernelAddressSpace");
    if (!object_address) {
        LOG_ERROR("Failed to allocate the kernel address-space descriptor");
        return 0;
    }
    if (!write_guest_memory(mem, object_address, &address_space, sizeof(address_space))) {
        free(mem, object_address);
        LOG_ERROR("Failed to initialize the kernel address-space descriptor");
        return 0;
    }

    state.entries.emplace(kernel_address_space_id, SysmemGuidEntry{ .object = object_address });
    LOG_WARN("Created a minimal kernel address-space descriptor; native partitions and MMU context are not emulated");
    return object_address;
}

static GuestMspaceStatus create_heap_segment(MemState &mem, const std::string &name, SceSize size, KernelHeapSegment &segment, Address backing = 0) {
    const bool owns_backing = !backing;
    if (owns_backing) {
        backing = alloc(mem, size, name.c_str());
        if (!backing)
            return GuestMspaceStatus::exhausted;
    }

    Address space = 0;
    const GuestMspaceStatus status = guest_mspace_op(mem, GuestMspaceOp::create, 0, backing, size, 0, space);
    if (status != GuestMspaceStatus::success) {
        if (owns_backing)
            free(mem, backing);
        return status;
    }

    segment = { backing, space, size, owns_backing };
    return GuestMspaceStatus::success;
}

EXPORT(int, ksceGUIDClose) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReferObject, SceUID guid, Ptr<Ptr<void>> object_ptr) {
    TRACY_FUNC(ksceGUIDReferObject, guid, object_ptr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (object_ptr) {
        if (!is_valid_addr_len(mem, object_ptr.address(), sizeof(Address)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const Address null_object = 0;
        if (!write_guest_memory(mem, object_ptr.address(), &null_object, sizeof(null_object)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    if (guid < 0 || !(guid & 1) || (guid & 0x40000000))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<SysmemGuidRegistryState>();
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(guid);
    if (entry == state->entries.end() || !entry->second.object)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (!is_valid_addr_len(mem, entry->second.object, sizeof(Address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (object_ptr && !write_guest_memory(mem, object_ptr.address(), &entry->second.object, sizeof(Address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    ++entry->second.reference_count;
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceGUIDReferObjectWithClass, SceUID guid, Ptr<const void> class_ptr, Ptr<void> *object_ptr) {
    TRACY_FUNC(ksceGUIDReferObjectWithClass, guid, class_ptr, object_ptr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!class_ptr || !is_valid_addr_len(mem, class_ptr.address(), 0x2C))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<SysmemGuidRegistryState>();
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(guid);
    if (entry == state->entries.end() || !entry->second.object) {
        const SceUID process_id = emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
        LOG_ERROR("{}: GUID {} has no registered object for process {} (class {})", export_name,
            log_hex(guid), process_id, log_hex(class_ptr.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }

    if (entry->second.class_address != class_ptr.address())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    if (!is_valid_addr_len(mem, entry->second.object, sizeof(Address) * 2))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const auto object_class = Ptr<Address>(entry->second.object + sizeof(Address)).get(mem);
    if (!object_class)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (*object_class != entry->second.class_address)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);

    if (object_ptr)
        *object_ptr = Ptr<void>(entry->second.object);
    ++entry->second.reference_count;
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceGUIDReferObjectWithClassLevel) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReleaseObject, SceUID guid) {
    TRACY_FUNC(ksceGUIDReleaseObject, guid);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (guid < 0 || !(guid & 1) || (guid & 0x40000000))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(caller->cpu->mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<SysmemGuidRegistryState>();
    const std::lock_guard lock(state->mutex);
    const auto entry = state->entries.find(guid);
    if (entry == state->entries.end() || !entry->second.object || !entry->second.reference_count)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    --entry->second.reference_count;
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelAddressSpaceVAtoPABySW) {
    return UNIMPLEMENTED();
}

struct HeapAllocation {
    Address address = 0;
    Address space = 0;
    KernelHeapSegment mapped_segment{};
};

static HeapAllocation allocate_heap_memory(EmuEnvState &emuenv, SceUID tid, SceUID heap_id, SceSize size, SceSize alignment) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(tid);
    if (!caller)
        return {};

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const auto heap = state->heaps.find(heap_id);
    if (heap == state->heaps.end() || heap->second.mem != &caller->cpu->mem) {
        LOG_WARN("ksceKernelAllocHeapMemory: unknown heap {} for thread '{}' ({}) PC {} LR {}",
            log_hex(heap_id), caller->name, tid, log_hex(caller->cpu->get_pc()), log_hex(caller->cpu->get_lr()));
        return {};
    }

    KernelHeap &kernel_heap = heap->second;
    const GuestMspaceOp allocation_op = alignment ? GuestMspaceOp::memalign : GuestMspaceOp::malloc;
    auto allocate_from_segment = [&](const KernelHeapSegment &segment, Address &result) {
        return guest_mspace_op(*kernel_heap.mem, allocation_op, segment.space, 0, size, alignment, result);
    };
    for (const KernelHeapSegment &segment : kernel_heap.segments) {
        Address result = 0;
        const GuestMspaceStatus status = allocate_from_segment(segment, result);
        if (status == GuestMspaceStatus::success)
            return { result, segment.space, {} };
        if (status != GuestMspaceStatus::exhausted) {
            LOG_WARN("ksceKernelAllocHeapMemory: allocation from heap {} failed ({})",
                log_hex(heap_id), static_cast<int>(status));
            return {};
        }
    }

    if (!kernel_heap.auto_extend) {
        LOG_WARN("ksceKernelAllocHeapMemory: allocation of {} bytes from heap {} failed (exhausted)", size, log_hex(heap_id));
        return {};
    }

    constexpr uint64_t heap_overhead = KiB(16);
    const uint64_t required_size = std::max<uint64_t>(kernel_heap.initial_size, uint64_t(size) + heap_overhead);
    const uint64_t aligned_size = (required_size + STANDARD_PAGE_SIZE - 1) & ~(uint64_t(STANDARD_PAGE_SIZE) - 1);
    if (aligned_size > std::numeric_limits<SceSize>::max()) {
        LOG_WARN("ksceKernelAllocHeapMemory: extension size for heap {} exceeds addressable size", log_hex(heap_id));
        return {};
    }
    uint64_t current_size = 0;
    for (const KernelHeapSegment &segment : kernel_heap.segments)
        current_size += segment.size;
    if (kernel_heap.has_max_size && (current_size > kernel_heap.max_size || aligned_size > kernel_heap.max_size - current_size)) {
        LOG_WARN("ksceKernelAllocHeapMemory: extending heap {} by {} bytes would exceed its {}-byte maximum",
            log_hex(heap_id), aligned_size, kernel_heap.max_size);
        return {};
    }

    KernelHeapSegment segment{};
    const GuestMspaceStatus create_status = create_heap_segment(*kernel_heap.mem, kernel_heap.name,
        static_cast<SceSize>(aligned_size), segment);
    if (create_status != GuestMspaceStatus::success) {
        LOG_WARN("ksceKernelAllocHeapMemory: could not extend heap {} ({})", log_hex(heap_id), static_cast<int>(create_status));
        return {};
    }

    kernel_heap.segments.push_back(segment);
    Address result = 0;
    const GuestMspaceStatus status = allocate_from_segment(segment, result);
    if (status != GuestMspaceStatus::success) {
        const std::array<Address, 1> spaces{ segment.space };
        guest_mspace_destroy_many(*kernel_heap.mem, spaces);
        free(*kernel_heap.mem, segment.backing);
        kernel_heap.segments.pop_back();
        LOG_WARN("ksceKernelAllocHeapMemory: allocation of {} bytes from extended heap {} failed ({})",
            size, log_hex(heap_id), static_cast<int>(status));
        return {};
    }
    return { result, segment.space, segment };
}

static void free_heap_allocation(EmuEnvState &emuenv, SceUID tid, SceUID heap_id, const HeapAllocation &allocation) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(tid);
    if (!caller || !allocation.address || !allocation.space)
        return;

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const auto heap = state->heaps.find(heap_id);
    if (heap == state->heaps.end() || heap->second.mem != &caller->cpu->mem)
        return;
    Address ignored = 0;
    const GuestMspaceStatus status = guest_mspace_op(*heap->second.mem, GuestMspaceOp::free,
        allocation.space, allocation.address, 0, 0, ignored);
    if (status != GuestMspaceStatus::success)
        LOG_WARN("ksceKernelAllocHeapMemoryWithOption: failed to release allocation after option write failure ({})",
            static_cast<int>(status));
}

EXPORT(Ptr<void>, ksceKernelAllocHeapMemory, SceUID heap_id, SceSize size) {
    const HeapAllocation allocation = allocate_heap_memory(emuenv, thread_id, heap_id, size, 0);
    return Ptr<void>(allocation.address);
}

EXPORT(Ptr<void>, ksceKernelAllocHeapMemoryWithOption, SceUID heap_id, SceSize size, Ptr<SceAllocOpt> opt_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};

    SceAllocOpt options{};
    if (opt_ptr) {
        MemState &mem = caller->cpu->mem;
        if (!read_guest_memory(mem, opt_ptr.address(), &options, sizeof(options))) {
            LOG_WARN("ksceKernelAllocHeapMemoryWithOption: unreadable options at {}", log_hex(opt_ptr.address()));
            return {};
        }
        if (options.size != sizeof(options)) {
            LOG_WARN("ksceKernelAllocHeapMemoryWithOption: invalid option size {} (expected {})",
                options.size, sizeof(options));
            return {};
        }
        if (!write_guest_memory(mem, opt_ptr.address(), &options, sizeof(options))) {
            LOG_WARN("ksceKernelAllocHeapMemoryWithOption: unwritable options at {}", log_hex(opt_ptr.address()));
            return {};
        }
    }

    const HeapAllocation allocation = allocate_heap_memory(emuenv, thread_id, heap_id, size, options.align);
    if (opt_ptr) {
        options.mmap_kind = allocation.mapped_segment.backing ? 1 : 0;
        options.mmap_base = Ptr<void>(allocation.mapped_segment.backing);
        options.mmap_size = allocation.mapped_segment.size;
        if (!write_guest_memory(caller->cpu->mem, opt_ptr.address(), &options, sizeof(options))) {
            LOG_WARN("ksceKernelAllocHeapMemoryWithOption: could not write allocation results at {}",
                log_hex(opt_ptr.address()));
            free_heap_allocation(emuenv, thread_id, heap_id, allocation);
            return {};
        }
    }
    return Ptr<void>(allocation.address);
}

EXPORT(int, ksceKernelAllocHeapMemoryFromGlobalHeap) {
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt, SceSize size, Ptr<SceAllocOpt> opt_ptr) {
    TRACY_FUNC(ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt, size, opt_ptr.address());
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt: unknown thread {}", thread_id);
        return {};
    }

    MemState &mem = caller->cpu->mem;
    SceAllocOpt options{};
    if (opt_ptr) {
        if (!read_guest_memory(mem, opt_ptr.address(), &options, sizeof(options))) {
            LOG_WARN("ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt: unreadable options at {}", log_hex(opt_ptr.address()));
            return {};
        }
        if (options.size != sizeof(options)) {
            LOG_WARN("ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt: invalid option size {} (expected {})",
                options.size, sizeof(options));
            return {};
        }
    }

    const Address address = alloc_aligned(mem, size, "SceKernelGlobalHeap", options.align);
    if (!address) {
        LOG_WARN("ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt: allocation of {} bytes failed", size);
        return {};
    }

    if (opt_ptr) {
        options.mmap_kind = 0;
        options.mmap_base = Ptr<void>(0);
        options.mmap_size = 0;
        if (!write_guest_memory(mem, opt_ptr.address(), &options, sizeof(options))) {
            LOG_WARN("ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt: could not write allocation results at {}",
                log_hex(opt_ptr.address()));
            free(mem, address);
            return {};
        }
    }

    return Ptr<void>(address);
}

EXPORT(int, ksceKernelAllocHeapMemoryWithOpt1) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, ksceKernelAllocMemBlock, Ptr<const char> name, SceKernelMemBlockType type, SceSize size, Ptr<SceKernelAllocMemBlockOptKernel> opt) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &caller_mem = caller->cpu->mem;
    MemState &mem = emuenv.mem;

    const MemBlockTypeInfo *type_info = find_type_info(type);
    if (!type_info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE);
    if (!emuenv.kernel.is_primary_address_space(caller_mem)) {
        if (const SceInt32 error = type_error(type))
            return RET_ERROR(error);
        if (opt) {
            LOG_WARN("ksceKernelAllocMemBlock: secondary allocation only supports default options");
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);
        }
        UidName block_name;
        if (const SceInt32 error = copy_uid_name(caller_mem, name, 0, block_name))
            return RET_ERROR(error);
        Address base = 0;
        return allocate_secondary_process_memblock(emuenv, caller_mem, std::string(block_name.data()), type, size, base);
    }
    UidName block_name;
    if (const SceInt32 error = copy_uid_name(caller_mem, name, 0, block_name))
        return RET_ERROR(error);
    SceKernelAllocMemBlockOptKernel kernel_opt{};
    if (opt) {
        constexpr SceUInt32 IMPLEMENTED_ATTRS = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE
            | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN
            | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_CLIENT_INFO;
        SceUInt32 attr;
        if (!copy_from_guest(caller_mem, &attr, opt.address() + offsetof(SceKernelAllocMemBlockOptKernel, attr), sizeof(attr)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        if (const SceUInt32 ignored = attr & ~IMPLEMENTED_ATTRS)
            LOG_WARN("ksceKernelAllocMemBlock: ignoring attributes {} of block {}", log_hex(ignored), block_name.data());
        kernel_opt.attr = attr & IMPLEMENTED_ATTRS;
        if ((attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE)
            && !copy_from_guest(caller_mem, &kernel_opt.vbase, opt.address() + offsetof(SceKernelAllocMemBlockOptKernel, vbase), sizeof(kernel_opt.vbase)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        if (attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT) {
            if (!copy_from_guest(caller_mem, &kernel_opt.alignment, opt.address() + offsetof(SceKernelAllocMemBlockOptKernel, alignment), sizeof(kernel_opt.alignment)))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
            if (kernel_opt.alignment && !std::has_single_bit(kernel_opt.alignment))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        }
        if (attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_CLIENT_INFO) {
            if (!copy_from_guest(caller_mem, &kernel_opt.openFlags, opt.address() + offsetof(SceKernelAllocMemBlockOptKernel, openFlags), sizeof(kernel_opt.openFlags))
                || !copy_from_guest(caller_mem, &kernel_opt.capabilities, opt.address() + offsetof(SceKernelAllocMemBlockOptKernel, capabilities), sizeof(kernel_opt.capabilities)))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        }
    }

    if (const SceInt32 error = check_user_size(*type_info, size))
        return RET_ERROR(error);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto block = alloc_block(mem, *state, block_name.data(), *type_info, size, kernel_opt);
    if (!block)
        return RET_ERROR(block.error());
    if (const SceInt32 error = open_block(emuenv.kernel, *state, *block))
        return RET_ERROR(error);
    return (*block)->uid;
}

EXPORT(int, ksceKernelAllocMemBlockWithInfo) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelCreateClass, Ptr<void> class_ptr, Ptr<const char> name_ptr, Ptr<void> uidclass_ptr, SceSize itemsize, Ptr<void> create_callback, Ptr<void> destroy_callback) {
    TRACY_FUNC(ksceKernelCreateClass, class_ptr, name_ptr, uidclass_ptr, itemsize, create_callback, destroy_callback);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!class_ptr || !name_ptr || !uidclass_ptr || itemsize > std::numeric_limits<SceUInt16>::max())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!is_valid_addr_len(mem, class_ptr.address(), sizeof(GuestUidClass)) || !is_valid_addr_len(mem, uidclass_ptr.address(), sizeof(GuestUidClass)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::string class_name;
    if (!read_uid_class_name(mem, name_ptr.address(), class_name))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (class_name.empty())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<SysmemUidClassState>();
    const std::lock_guard lock(state->mutex);
    if (!state->root_class)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    GuestUidClass root{};
    if (!read_uid_class(mem, state->root_class, root))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceUInt32 class_index = root.attributes & 0xFFu;
    Address current = root.next;
    for (size_t count = 0; current != state->root_class && count < 256; ++count) {
        GuestUidClass existing{};
        if (!read_uid_class(mem, current, existing))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        class_index = std::max(class_index, existing.attributes & 0xFFu);
        if (current == class_ptr.address())
            return SCE_KERNEL_OK;

        std::string existing_name;
        if (!read_uid_class_name(mem, existing.name, existing_name))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        if (existing_name == class_name)
            return SCE_KERNEL_OK;
        current = existing.next;
    }
    if (current != state->root_class)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    GuestUidClass new_class{};
    new_class.next = state->root_class;
    new_class.root = state->root_class;
    new_class.prev = root.prev;
    new_class.name = name_ptr.address();
    new_class.uidclass = uidclass_ptr.address();
    new_class.attributes = class_index == 0xFFu ? class_index : class_index + 1;
    new_class.itemsize = static_cast<SceUInt16>(itemsize);
    const SceUInt32 aligned_size = aligned_uid_class_size(itemsize);
    if (aligned_size > std::numeric_limits<SceUInt16>::max())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    new_class.itemsize_aligned = static_cast<SceUInt16>(aligned_size);
    new_class.default_object_type = 0;
    new_class.create_callback = create_callback.address();
    new_class.destroy_callback = destroy_callback.address();
    new_class.magic = 0xABCE9DA5;

    const Address tail_address = root.prev;
    GuestUidClass tail{};
    if (!read_uid_class(mem, tail_address, tail))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    tail.next = class_ptr.address();
    if (tail_address == state->root_class)
        root.next = class_ptr.address();
    root.prev = class_ptr.address();
    if (!write_guest_memory(mem, class_ptr.address(), &new_class, sizeof(new_class)) || (tail_address != state->root_class && !write_guest_memory(mem, tail_address, &tail, sizeof(tail))) || !write_guest_memory(mem, state->root_class, &root, sizeof(root)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return SCE_KERNEL_OK;
}

EXPORT(SceUID, ksceKernelCreateHeap, Ptr<const char> name_ptr, SceSize size, Ptr<const SceKernelHeapCreateOpt> opt_ptr) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!name_ptr || size == 0) {
        LOG_WARN("ksceKernelCreateHeap: invalid name pointer {} or size {}", log_hex(name_ptr.address()), size);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }

    MemState &mem = caller->cpu->mem;
    const char *name = name_ptr.get(mem);
    if (!name)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceKernelHeapCreateOpt options{};
    if (opt_ptr) {
        SceSize option_size = 0;
        if (!read_guest_memory(mem, opt_ptr.address(), &option_size, sizeof(option_size)) || option_size < sizeof(option_size))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        const SceSize bytes_to_copy = std::min<SceSize>(option_size, sizeof(options));
        if (!read_guest_memory(mem, opt_ptr.address(), &options, bytes_to_copy))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    constexpr SceUInt32 supported_flags = SCE_KERNEL_HEAP_ATTR_HAS_AUTO_EXTEND
        | SCE_KERNEL_HEAP_ATTR_HAS_MAX_SIZE
        | SCE_KERNEL_HEAP_ATTR_HAS_MEMBLOCK
        | SCE_KERNEL_HEAP_ATTR_HAS_MEMORY_TYPE
        | SCE_KERNEL_HEAP_ATTR_HAS_PID
        | SCE_KERNEL_HEAP_ATTR_HAS_HEAP;
    if (options.attr & ~supported_flags) {
        LOG_WARN("ksceKernelCreateHeap: unsupported option flags {}", log_hex(options.attr));
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    constexpr SceUInt32 unsupported_flags = SCE_KERNEL_HEAP_ATTR_HAS_PID
        | SCE_KERNEL_HEAP_ATTR_HAS_HEAP;
    if (options.attr & unsupported_flags) {
        LOG_WARN("ksceKernelCreateHeap: options {} require heap backing that is not modeled", log_hex(options.attr & unsupported_flags));
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    const bool has_max_size = (options.attr & SCE_KERNEL_HEAP_ATTR_HAS_MAX_SIZE) != 0;
    if (has_max_size && (options.size < offsetof(SceKernelHeapCreateOpt, max_size) + sizeof(options.max_size) || options.max_size < size)) {
        LOG_WARN("ksceKernelCreateHeap: invalid maximum size {} for initial size {} (option size {})",
            options.max_size, size, options.size);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    const bool auto_extend = (options.attr & SCE_KERNEL_HEAP_ATTR_HAS_AUTO_EXTEND) != 0;
    if (options.attr & SCE_KERNEL_HEAP_ATTR_HAS_MEMORY_TYPE)
        LOG_WARN("ksceKernelCreateHeap: requested memory type {} is not modeled", options.memtype);

    std::shared_ptr<MemBlockOpenLease> memblock_lease;
    Address backing = 0;
    if (options.attr & SCE_KERNEL_HEAP_ATTR_HAS_MEMBLOCK) {
        if (options.size < offsetof(SceKernelHeapCreateOpt, mem_block) + sizeof(options.mem_block)
            || options.mem_block <= 0)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        if (!emuenv.kernel.is_primary_address_space(mem))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_CONTEXT);

        const auto state = emuenv.kernel.obj_store.get<SysmemState>();
        std::expected<MemBlockRef, SceInt32> block = std::unexpected(SCE_KERNEL_ERROR_INVALID_UID);
        {
            const std::lock_guard<std::mutex> guard(state->mutex);
            block = find_block(emuenv.kernel, options.mem_block);
            if (!block)
                return RET_ERROR(block.error());
            if (size > (*block)->size || !is_valid_addr_len(mem, (*block)->vbase, size))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
            memblock_lease = std::make_shared<MemBlockOpenLease>(*block);
        }
        backing = (*block)->vbase;
    }

    KernelHeapSegment segment{};
    const GuestMspaceStatus status = create_heap_segment(mem, name, size, segment, backing);
    if (status != GuestMspaceStatus::success) {
        LOG_WARN("ksceKernelCreateHeap: creating {}-byte heap '{}' failed ({})", size, name, static_cast<int>(status));
        return RET_ERROR(status == GuestMspaceStatus::exhausted ? SCE_KERNEL_ERROR_NO_MEMORY : SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const SceUID heap_id = emuenv.kernel.get_next_uid();
    KernelHeap kernel_heap{ &mem, size, options.max_size, has_max_size, auto_extend, name, { segment } };
    kernel_heap.memblock_lease = std::move(memblock_lease);
    state->heaps.emplace(heap_id, std::move(kernel_heap));
    return heap_id;
}

EXPORT(int, ksceKernelCreateUidObj2) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateUidObjForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateUserUidForClass) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateUserUidForName) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateUserUidForNameWithClass) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelDeleteHeap, SceUID heap_id) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    MemState *mem = nullptr;
    {
        const std::lock_guard<std::mutex> guard(state->mutex);
        const auto heap = state->heaps.find(heap_id);
        if (heap == state->heaps.end() || heap->second.mem != &caller->cpu->mem)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

        mem = heap->second.mem;
        std::vector<Address> spaces;
        spaces.reserve(heap->second.segments.size());
        for (const KernelHeapSegment &segment : heap->second.segments)
            spaces.push_back(segment.space);
        if (!guest_mspace_destroy_many(*mem, spaces))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        for (const KernelHeapSegment &segment : heap->second.segments) {
            if (segment.owns_backing)
                free(*mem, segment.backing);
        }
        state->heaps.erase(heap);
    }
    return 0;
}

EXPORT(SceInt32, sceKernelShrinkHeap, SceUID heap_id) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const auto heap = state->heaps.find(heap_id);
    if (heap == state->heaps.end() || heap->second.mem != &caller->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_HEAP_ID);

    KernelHeap &kernel_heap = heap->second;
    if (kernel_heap.segments.size() < 2)
        return SCE_KERNEL_OK;

    std::vector<Address> released_spaces;
    for (auto segment = std::next(kernel_heap.segments.begin()); segment != kernel_heap.segments.end(); ++segment) {
        GuestMspaceStats stats{};
        if (!guest_mspace_stats(*kernel_heap.mem, segment->space, stats))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        if (stats.current_in_use == 0)
            released_spaces.push_back(segment->space);
    }
    if (released_spaces.empty())
        return SCE_KERNEL_OK;
    if (!guest_mspace_destroy_many(*kernel_heap.mem, released_spaces))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    for (auto segment = std::next(kernel_heap.segments.begin()); segment != kernel_heap.segments.end();) {
        if (std::find(released_spaces.begin(), released_spaces.end(), segment->space) == released_spaces.end()) {
            ++segment;
            continue;
        }
        if (segment->owns_backing)
            free(*kernel_heap.mem, segment->backing);
        segment = kernel_heap.segments.erase(segment);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelFindMemBlock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFindMemBlockByAddr) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFindMemBlockByAddrForDefaultSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFindMemBlockByAddrForPid) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelFindMemBlockForPid, SceUID pid, SceUInt32 mode, Address address, SceSize size) {
    TRACY_FUNC(ksceKernelFindMemBlockForPid, pid, mode, address, size);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (pid != 0) {
        const auto identity = emuenv.kernel.get_process_identity(mem);
        if (!identity || identity->pid != pid)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    }
    if (!(mode & 0x33) || size == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const uint64_t end = uint64_t(address) + size;
    if (end > (uint64_t{ 1 } << 32))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!is_valid_addr_len(mem, address, size))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);

    const uint64_t first_page = address & ~uint64_t(STANDARD_PAGE_SIZE - 1);
    const uint64_t end_page = (end + STANDARD_PAGE_SIZE - 1) & ~uint64_t(STANDARD_PAGE_SIZE - 1);
    for (uint64_t page = first_page; page < end_page; page += STANDARD_PAGE_SIZE) {
        MemPerm permission = MemPerm::ReadWrite;
        if (!is_protecting(mem, static_cast<Address>(page), &permission))
            continue;
        const bool readable = permission == MemPerm::ReadOnly || permission == MemPerm::ReadWrite;
        const bool writable = permission == MemPerm::WriteOnly || permission == MemPerm::ReadWrite;
        if (((mode & 0x10) && !readable) || ((mode & 0x20) && !writable))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PERMISSION);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelFirstDifferentBlock32User) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFirstDifferentBlock64User) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFirstDifferentBlock64UserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFirstDifferentIntUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFreeHeapMemory, SceUID heap_id, Ptr<void> address) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const auto heap = state->heaps.find(heap_id);
    if (heap == state->heaps.end() || heap->second.mem != &caller->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    for (const KernelHeapSegment &segment : heap->second.segments) {
        Address result = 0;
        if (guest_mspace_op(*heap->second.mem, GuestMspaceOp::free, segment.space,
                address.address(), 0, 0, result)
            == GuestMspaceStatus::success)
            return 0;
    }
    return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
}

EXPORT(int, ksceKernelFreeHeapMemoryFromGlobalHeap) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelFreeMemBlock, SceUID uid) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        const SceInt32 result = free_secondary_process_memblock(emuenv, mem, uid, false, true);
        return result < 0 ? RET_ERROR(result) : result;
    }
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    return free_block_by_uid(emuenv.kernel, mem, *state, uid, thread_id);
}

EXPORT(SceInt32, ksceKernelGUIDGetObject, SceUID guid, Ptr<void> *object_ptr) {
    TRACY_FUNC(ksceKernelGUIDGetObject, guid, object_ptr);
    if (!object_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (guid < 0 || !(guid & 1) || (guid & 0x40000000))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = process_store->get_or_create<SysmemGuidRegistryState>();
    const std::lock_guard lock(state->mutex);

    Address object_address = 0;
    if (guid == 0x10007) {
        object_address = sysmem_get_or_create_kernel_address_space(mem, *state);
        if (!object_address)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    } else if (const auto entry = state->entries.find(guid); entry != state->entries.end()) {
        object_address = entry->second.object;
    }

    if (!object_address) {
        LOG_DEBUG("ksceKernelGUIDGetObject: GUID {} is not registered in this process", log_hex(guid));
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }

    *object_ptr = Ptr<void>(object_address);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelGetClassForPidForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetClassForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetMemBlockBase, SceUID uid, Ptr<Ptr<void>> basep) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem))
        return CALL_EXPORT(sceKernelGetMemBlockBase, uid, basep);
    if (!basep)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const auto block = find_block(emuenv.kernel, uid);
    if (!block)
        return RET_ERROR(block.error());
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem) && find_type_info((*block)->type))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    const Ptr<void> base((*block)->vbase);
    if (!write_guest_memory(caller->cpu->mem, basep.address(), &base, sizeof(base)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelGetMemBlockMappedBase) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetMemBlockPARange) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetMemBlockPaddrListForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetMemBlockVBase) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetNameForPidByUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetNameForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetNameForUid2) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetObjectForPidForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetObjectForUidForAttr) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetObjectForUidForClassTree) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPaddrListForLargePage) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPaddrListForSmallPage) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPaddrPair, Ptr<const SceKernelVARange> range_ptr, Ptr<SceKernelPARange> out_ptr) {
    TRACY_FUNC(ksceKernelGetPaddrPair, range_ptr.address(), out_ptr.address());
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!range_ptr || !out_ptr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    SceKernelVARange range{};
    if (!read_guest_memory(mem, range_ptr.address(), &range, sizeof(range)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (range.size == 0)
        return 0;
    if (!is_valid_addr_len(mem, range.addr, range.size))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);

    // Software DMA uses the guest virtual address as its physical-address alias.
    const SceKernelPARange physical_range{ range.addr, range.size };
    if (!write_guest_memory(mem, out_ptr.address(), &physical_range, sizeof(physical_range)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return 0;
}

EXPORT(int, ksceKernelGetPaddrPairForLargePage) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPaddrPairForSmallPage) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPhysicalMemoryType) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetPidContext) {
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, ksceKernelGetUidClass) {
    TRACY_FUNC(ksceKernelGetUidClass);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return {};

    MemState &mem = caller->cpu->mem;
    ObjectStore *process_store = emuenv.kernel.get_process_object_store(mem);
    if (!process_store)
        return {};
    const auto state = process_store->get_or_create<SysmemUidClassState>();
    const std::lock_guard lock(state->mutex);
    if (state->root_class)
        return Ptr<void>(state->root_class);

    constexpr char root_name[] = "SceUIDClass";
    const Address name_address = alloc(mem, sizeof(root_name), "SceUIDClass name");
    const Address class_address = alloc(mem, sizeof(GuestUidClass), "SceUIDClass");
    if (!name_address || !class_address) {
        if (name_address)
            free(mem, name_address);
        if (class_address)
            free(mem, class_address);
        LOG_ERROR("ksceKernelGetUidClass: failed to allocate the guest UID class");
        return {};
    }

    GuestUidClass root{};
    root.next = class_address;
    root.root = class_address;
    root.prev = class_address;
    root.name = name_address;
    root.attributes = 1;
    root.itemsize = sizeof(SceUInt64);
    root.itemsize_aligned = sizeof(SceUInt64);
    root.magic = 0xABCE9DA5;
    if (!write_guest_memory(mem, name_address, root_name, sizeof(root_name)) || !write_guest_memory(mem, class_address, &root, sizeof(root))) {
        free(mem, name_address);
        free(mem, class_address);
        LOG_ERROR("ksceKernelGetUidClass: failed to initialize the guest UID class");
        return {};
    }

    state->root_class = class_address;
    return Ptr<void>(class_address);
}

EXPORT(int, ksceKernelIsPaddrWithinSameSectionForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelKernelUidForUserUidForClass) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMapBlockUserVisible) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMapBlockUserVisibleWithFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMapUserBlock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockDecRefCounterAndReleaseUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockGetInfoEx) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockGetInfoExForVisibilityLevel) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockGetSomeSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockIncRefCounterAndReleaseUid) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelMemBlockRelease, SceUID uid) {
    TRACY_FUNC(ksceKernelMemBlockRelease, uid);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    ObjectStore *const store = emuenv.kernel.get_process_object_store(mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = store->get<UserMapState>();
    if (state) {
        const std::lock_guard lock(state->mutex);
        const auto mapping = state->mappings.find(uid);
        if (mapping != state->mappings.end()) {
            const SceInt32 result = cleanup_user_map(mem, mapping->second, true);
            if (result < 0)
                return RET_ERROR(result);
            state->mappings.erase(mapping);
            return SCE_KERNEL_OK;
        }
    }
    return CALL_EXPORT(ksceKernelFreeMemBlock, uid);
}

EXPORT(int, ksceKernelMemBlockType2Memtype) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemBlockTypeGetPrivileges) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeRelease) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeReleaseForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeReleaseWithPerm) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeRetain) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeRetainForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemRangeRetainWithPerm) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemcpyKernelToUser, Ptr<void> dst, Ptr<const void> src, SceSize len) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!dst || !src || !copy_guest_memory(caller->cpu->mem, dst.address(), src.address(), len)) {
        LOG_WARN("ksceKernelMemcpyKernelToUser rejected caller-process ranges dst={} src={} len={}",
            log_hex(dst.address()), log_hex(src.address()), len);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return 0;
}

EXPORT(int, ksceKernelMemcpyKernelToUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemcpyKernelToUserForPidUnchecked) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemcpyUserToKernel, Ptr<void> dst, Ptr<const void> src, SceSize len) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!dst || !src || !copy_guest_memory(caller->cpu->mem, dst.address(), src.address(), len)) {
        LOG_WARN("ksceKernelMemcpyUserToKernel rejected caller-process ranges dst={} src={} len={}",
            log_hex(dst.address()), log_hex(src.address()), len);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return 0;
}

EXPORT(int, ksceKernelMemcpyUserToKernelForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemcpyUserToUser) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelMemcpyUserToUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelOpenUidForName) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelProcModeVAtoPA) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelProcUserMap) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelRemapBlock) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelRoMemcpyKernelToUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSetNameForPidForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSetObjectForUid) {
    return UNIMPLEMENTED();
}

static SceInt32 strncpy_caller_memory(EmuEnvState &emuenv, SceUID thread_id, Ptr<char> dst, Ptr<const char> src,
    SceSize len, const char *export_name) {
    if (len == 0)
        return 0;

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!dst || !src) {
        LOG_WARN("{} rejected null caller-process ranges dst={} src={} len={}", export_name,
            log_hex(dst.address()), log_hex(src.address()), len);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    const uint64_t address_space_size = uint64_t(std::numeric_limits<Address>::max()) + 1;
    if (uint64_t(dst.address()) + len > address_space_size || uint64_t(src.address()) + len > address_space_size) {
        LOG_WARN("{} rejected overflowing caller-process ranges dst={} src={} len={}", export_name,
            log_hex(dst.address()), log_hex(src.address()), len);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    MemState &mem = caller->cpu->mem;
    std::array<char, 256> buffer{};
    bool terminated = false;
    SceSize copied = 0;
    for (SceSize offset = 0; offset < len;) {
        const Address source_address = static_cast<Address>(uint64_t(src.address()) + offset);
        const Address destination_address = static_cast<Address>(uint64_t(dst.address()) + offset);
        const SceSize chunk_size = std::min<SceSize>({ len - offset, static_cast<SceSize>(buffer.size()),
            STANDARD_PAGE_SIZE - (source_address & (STANDARD_PAGE_SIZE - 1)),
            STANDARD_PAGE_SIZE - (destination_address & (STANDARD_PAGE_SIZE - 1)) });
        SceSize source_size = 0;
        if (!terminated) {
            if (!read_guest_memory(mem, source_address, buffer.data(), chunk_size)) {
                LOG_WARN("{} rejected caller-process source range src={} len={}", export_name,
                    log_hex(src.address()), len);
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            }
            source_size = chunk_size;
            if (const auto *nul = static_cast<const char *>(std::memchr(buffer.data(), '\0', chunk_size))) {
                source_size = static_cast<SceSize>(nul - buffer.data()) + 1;
                copied += source_size - 1;
                terminated = true;
            } else {
                copied += chunk_size;
            }
        }
        if (!write_guest_memory_padded(mem, destination_address, buffer.data(), source_size, chunk_size)) {
            LOG_WARN("{} rejected caller-process destination range dst={} len={}", export_name,
                log_hex(dst.address()), len);
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        }
        offset += chunk_size;
    }
    return static_cast<SceInt32>(copied);
}

EXPORT(SceInt32, ksceKernelStrncpyKernelToUser, Ptr<char> dst, Ptr<const char> src, SceSize len) {
    return strncpy_caller_memory(emuenv, thread_id, dst, src, len, export_name);
}

EXPORT(int, ksceKernelStrncpyUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelStrncpyUserToKernel, Ptr<char> dst, Ptr<const char> src, SceSize len) {
    return strncpy_caller_memory(emuenv, thread_id, dst, src, len, export_name);
}

EXPORT(int, ksceKernelStrnlenUser) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelStrnlenUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSwitchPidContext) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelSwitchVmaForPid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelUnmapMemBlock) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, ksceKernelUserMap, Ptr<const char> name_ptr, SceUInt32 map_type, Ptr<void> source_ptr, SceSize size,
    Ptr<Ptr<void>> mapped_base_out, Ptr<SceSize> mapped_size_out, Ptr<SceSize> offset_out) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    TRACY_FUNC(ksceKernelUserMap, name_ptr, map_type, source_ptr, size, mapped_base_out, mapped_size_out, offset_out);

    if (!name_ptr || !source_ptr || !mapped_base_out || !mapped_size_out || !offset_out || size == 0 || map_type < 1 || map_type > 3)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!is_valid_addr_len(mem, mapped_base_out.address(), sizeof(Address))
        || !is_valid_addr_len(mem, mapped_size_out.address(), sizeof(SceSize))
        || !is_valid_addr_len(mem, offset_out.address(), sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::array<char, 64> name_buffer{};
    const int name_size = strncpy_from_guest(mem, name_buffer.data(), name_ptr.address(), name_buffer.size());
    if (name_size < 0)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (static_cast<size_t>(name_size) == name_buffer.size())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const uint64_t source_end = uint64_t(source_ptr.address()) + size;
    if (source_end > (uint64_t{ 1 } << 32))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const Address source_page = source_ptr.address() & ~Address(STANDARD_PAGE_SIZE - 1);
    const SceSize offset = source_ptr.address() - source_page;
    const uint64_t rounded_end = (source_end + STANDARD_PAGE_SIZE - 1) & ~uint64_t(STANDARD_PAGE_SIZE - 1);
    const uint64_t mapped_size_64 = rounded_end - source_page;
    if (mapped_size_64 > std::numeric_limits<SceSize>::max())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const SceSize mapped_size = static_cast<SceSize>(mapped_size_64);
    if (!is_valid_addr_len(mem, source_page, mapped_size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    ObjectStore *const store = emuenv.kernel.get_process_object_store(mem);
    if (!store)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const auto state = store->get_or_create<UserMapState>();
    const GuestMemoryRange source_range{ source_ptr.address(), size };
    UserMapRecord mapping{};
    mapping.source_address = source_ptr.address();
    mapping.source_size = size;
    mapping.mapped_size = mapped_size;
    mapping.offset = offset;
    mapping.source_pin = pin_guest_memory(mem, std::span(&source_range, 1));
    if (!mapping.source_pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (mem.use_page_table) {
        const std::string block_name(name_buffer.data(), static_cast<size_t>(name_size));
        mapping.backing_base = alloc_aligned(mem, mapped_size, block_name.c_str(), STANDARD_PAGE_SIZE);
        mapping.mapped_base = alloc_aligned(mem, mapped_size, "SceUserMap", STANDARD_PAGE_SIZE);
        mapping.mapped_allocation = mapping.mapped_base != 0;
        if (!mapping.backing_base || !mapping.mapped_base) {
            cleanup_user_map(mem, mapping, false);
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        if (!copy_guest_memory(mem, mapping.backing_base, source_page, mapped_size)) {
            cleanup_user_map(mem, mapping, false);
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        auto *const backing = Ptr<uint8_t>(mapping.backing_base).get(mem);
        if (!backing || host_run_len(mem, mapping.backing_base, mapped_size) != mapped_size
            || !map_external_memory(mem, mapping.mapped_base, mapped_size, backing)) {
            cleanup_user_map(mem, mapping, false);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        mapping.external_mapping = true;
    } else {
        mapping.mapped_base = source_page;
    }

    if (!write_guest_memory(mem, mapped_base_out.address(), &mapping.mapped_base, sizeof(mapping.mapped_base))
        || !write_guest_memory(mem, mapped_size_out.address(), &mapping.mapped_size, sizeof(mapping.mapped_size))
        || !write_guest_memory(mem, offset_out.address(), &mapping.offset, sizeof(mapping.offset))) {
        cleanup_user_map(mem, mapping, false);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    const SceUID uid = emuenv.kernel.get_next_uid();
    {
        const std::lock_guard lock(state->mutex);
        if (!state->mappings.emplace(uid, mapping).second) {
            cleanup_user_map(mem, mapping, false);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    }
    return uid;
}

EXPORT(int, ksceKernelVARangeToPAVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelVAtoPA, Ptr<const void> va, Ptr<Address> pa) {
    TRACY_FUNC(ksceKernelVAtoPA, va, pa);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!pa)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = caller->cpu->mem;
    if (!va || !is_valid_addr_len(mem, va.address(), 1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    // Software DMA uses the guest virtual address as its address-space alias.
    const Address physical_address = va.address();
    if (!write_guest_memory(mem, pa.address(), &physical_address, sizeof(physical_address)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return SCE_KERNEL_OK;
}

EXPORT(int, kscePUIDClose) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, kscePUIDOpenByGUID, SceUID pid, SceUID guid) {
    // In the emulator there is no user/kernel UID separation.
    // Return the same UID (GUID == PUID).
    return guid;
}

EXPORT(SceUID, kscePUIDtoGUID, SceUID pid, SceUID puid) {
    // This emulator uses the same UID for process and kernel object references.
    static_cast<void>(pid);
    return puid;
}

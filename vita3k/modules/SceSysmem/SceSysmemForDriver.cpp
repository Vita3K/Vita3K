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
#include <kernel/sysmem_state.h>

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <util/align.h>

#include <util/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

static GuestMspaceStatus create_heap_segment(MemState &mem, const std::string &name, SceSize size, KernelHeapSegment &segment) {
    const Address backing = alloc(mem, size, name.c_str());
    if (!backing)
        return GuestMspaceStatus::exhausted;

    Address space = 0;
    const GuestMspaceStatus status = guest_mspace_op(mem, GuestMspaceOp::create, 0, backing, size, 0, space);
    if (status != GuestMspaceStatus::success) {
        free(mem, backing);
        return status;
    }

    segment = { backing, space, size };
    return GuestMspaceStatus::success;
}

EXPORT(int, ksceGUIDClose) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReferObject) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReferObjectWithClass) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReferObjectWithClassLevel) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceGUIDReleaseObject) {
    return UNIMPLEMENTED();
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
        LOG_WARN("ksceKernelAllocHeapMemory: unknown heap {}", log_hex(heap_id));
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
    LOG_DEBUG("ksceKernelAllocHeapMemory: extended heap {} by {} bytes", log_hex(heap_id), segment.size);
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

EXPORT(int, ksceKernelAllocHeapMemoryFromGlobalHeapWithOpt) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelAllocHeapMemoryWithOpt1) {
    return UNIMPLEMENTED();
}

// Where blocks of a user type go: CDRAM, the common dialog's memory, uncached main memory or main
// memory. Kernel types go to main memory.
static Address region_start(SceKernelMemBlockType type) {
    if (type & MEMBLOCK_TYPE_KERNEL_MASK)
        return USER_MAIN_BASE;
    const SceUInt32 partition_index = type & MEMBLOCK_TYPE_PARTITION_INDEX_MASK;
    const bool uncached = (type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) == MEMBLOCK_TYPE_MEMORY_ATTR_NORMAL_NC;
    if (partition_index == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDRAM)
        return USER_CDRAM_BASE;
    if (partition_index == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        return uncached ? USER_CDIALOG_UNCACHED_BASE : USER_CDIALOG_BASE;
    return uncached ? USER_UNCACHED_BASE : USER_MAIN_BASE;
}

// The smallest alignment of a block of the type, which for a user type depends on its ScePhyMemPart
static SceSize min_alignment(SceKernelMemBlockType type) {
    if (type & MEMBLOCK_TYPE_KERNEL_MASK)
        return MEMBLOCK_MIN_ALIGNMENT;
    switch (type & MEMBLOCK_TYPE_PHYMEMPART_MASK) {
    case MEMBLOCK_TYPE_PHYMEMPART_CDRAM:
        return MEMBLOCK_CDRAM_MIN_ALIGNMENT;
    case MEMBLOCK_TYPE_PHYMEMPART_PHYCONT:
        return MEMBLOCK_PHYCONT_MIN_ALIGNMENT;
    default:
        return MEMBLOCK_MIN_ALIGNMENT;
    }
}

// Adds size, negative for a freed block, to the allocated count of the partition a block of the type
// takes from. Common dialog blocks take from none.
static void count_block(SysmemState &state, SceKernelMemBlockType type, SceSSize size) {
    if ((type & MEMBLOCK_TYPE_PARTITION_INDEX_MASK) == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        return;
    switch (type & MEMBLOCK_TYPE_PHYMEMPART_MASK) {
    case MEMBLOCK_TYPE_PHYMEMPART_CDRAM:
        state.allocated_cdram += size;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_PHYCONT:
        state.allocated_phycont += size;
        break;
    case MEMBLOCK_TYPE_PHYMEMPART_CDIALOG:
        break;
    default:
        state.allocated_user += size;
        break;
    }
}

static bool takes_from_user(SceKernelMemBlockType type) {
    if ((type & MEMBLOCK_TYPE_PARTITION_INDEX_MASK) == MEMBLOCK_TYPE_PARTITION_INDEX_USER_CDIALOG)
        return false;
    switch (type & MEMBLOCK_TYPE_PHYMEMPART_MASK) {
    case MEMBLOCK_TYPE_PHYMEMPART_CDRAM:
    case MEMBLOCK_TYPE_PHYMEMPART_PHYCONT:
    case MEMBLOCK_TYPE_PHYMEMPART_CDIALOG:
        return false;
    default:
        return true;
    }
}

SceUID add_block(SysmemState &state, SceUID uid, const char *name, SceKernelMemBlockType type, Address base, SceSize size) {
    const auto block = std::make_shared<KernelMemBlock>();
    block->type = type;
    block->mappedBase = Ptr<void>(base);
    block->mappedSize = size;
    block->size = sizeof(SceKernelMemBlockInfo);
    // What the info calls report: the normal memory type bits of the memory attributes, and an app's
    // read and write access
    block->memoryType = ((type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) >> MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT) & SCE_KERNEL_MEMORY_TYPE_NORMAL;
    block->access = ((type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT) & (SCE_KERNEL_MEMORY_ACCESS_R | SCE_KERNEL_MEMORY_ACCESS_W);
    std::strncpy(block->name, name, SCE_UID_NAMELEN);
    state.blocks.emplace(uid, block);
    count_block(state, type, size);
    return uid;
}

EXPORT(SceUID, ksceKernelAllocMemBlock, const char *name, SceKernelMemBlockType type, SceSize size, SceKernelAllocMemBlockOptKernel *opt) {
    MemState &mem = emuenv.mem;

    if (!name || !size) {
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }

    SceSize alignment = min_alignment(type);
    Address base_address = 0;

    if (opt) {
        constexpr SceUInt32 IMPLEMENTED_ATTRS = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT
            | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_CLIENT_INFO;
        if (const SceUInt32 ignored = opt->attr & ~IMPLEMENTED_ATTRS)
            LOG_WARN("ksceKernelAllocMemBlock: ignoring attributes {} of block {}", log_hex(ignored), name);
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE) {
            base_address = opt->vbase.address();
        }
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT) {
            if (opt->alignment & (opt->alignment - 1))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
            alignment = std::max(alignment, opt->alignment);
        }
    }

    alignment = std::max(alignment, size & -size);

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);

    if (takes_from_user(type) && (static_cast<uint64_t>(state->allocated_user) + size > get_max_user_memory(emuenv)))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    Ptr<void> address;
    if (base_address) {
        Address addr = alloc_at(mem, base_address, size, name);
        if (!addr) {
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        address = Ptr<void>(addr);
    } else {
        address = Ptr<void>(alloc_aligned(mem, size, name, alignment, region_start(type)));
        if (!address) {
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
    }

    const SceUID uid = add_block(*state, emuenv.kernel.get_next_uid(), name, type, address.address(), size);
    if (uid < 0)
        return uid;
    if (opt && (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN)) {
        const auto block = state->blocks.at(uid);
        block->client_info.emplace();
        if (opt->attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_CLIENT_INFO) {
            block->client_info->open_flags = opt->openFlags;
            std::copy(std::begin(opt->capabilities), std::end(opt->capabilities), block->client_info->capabilities.begin());
        }
    }
    return uid;
}

EXPORT(int, ksceKernelAllocMemBlockWithInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelCreateClass) {
    return UNIMPLEMENTED();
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
    constexpr SceUInt32 unsupported_flags = SCE_KERNEL_HEAP_ATTR_HAS_MEMBLOCK
        | SCE_KERNEL_HEAP_ATTR_HAS_PID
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

    KernelHeapSegment segment{};
    const GuestMspaceStatus status = create_heap_segment(mem, name, size, segment);
    if (status != GuestMspaceStatus::success) {
        LOG_WARN("ksceKernelCreateHeap: creating {}-byte heap '{}' failed ({})", size, name, static_cast<int>(status));
        return RET_ERROR(status == GuestMspaceStatus::exhausted ? SCE_KERNEL_ERROR_NO_MEMORY : SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const std::lock_guard<std::mutex> guard(state->mutex);
    const SceUID heap_id = emuenv.kernel.get_next_uid();
    KernelHeap kernel_heap{ &mem, size, options.max_size, has_max_size, auto_extend, name, { segment } };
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
        for (const KernelHeapSegment &segment : heap->second.segments)
            free(*mem, segment.backing);
        state->heaps.erase(heap);
    }
    return 0;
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

EXPORT(int, ksceKernelFindMemBlockForPid) {
    return UNIMPLEMENTED();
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
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);

    const Blocks::const_iterator block = state->blocks.find(uid);
    if (block == state->blocks.end())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (block->second->open_clients.load(std::memory_order_relaxed) != 0)
        return RET_ERROR(SCE_KERNEL_ERROR_BLOCK_IN_USE);

    if (block->second->shared_backing)
        remove_external_mapping(emuenv.mem, block->second->shared_backing, block->second->mappedSize);
    free(emuenv.mem, block->second->mappedBase.address());
    if (!block->second->mirror)
        count_block(*state, block->second->type, -static_cast<SceSSize>(block->second->mappedSize));
    state->blocks.erase(block);
    return SCE_KERNEL_OK;
}

EXPORT(int, ksceKernelGUIDGetObject) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetClassForPidForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetClassForUid) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelGetMemBlockBase, SceUID uid, Ptr<void> *basep) {
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);

    const Blocks::const_iterator block = state->blocks.find(uid);
    if (block == state->blocks.end())
        return SCE_KERNEL_ERROR_INVALID_UID;

    *basep = block->second->mappedBase.address();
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

EXPORT(int, ksceKernelGetPaddrPair) {
    return UNIMPLEMENTED();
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

EXPORT(int, ksceKernelGetUidClass) {
    return UNIMPLEMENTED();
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

EXPORT(int, ksceKernelMemBlockRelease) {
    return UNIMPLEMENTED();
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

EXPORT(int, ksceKernelStrncpyKernelToUser) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelStrncpyUserForPid) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, ksceKernelStrncpyUserToKernel, Ptr<char> dst, Ptr<const char> src, SceSize len) {
    if (len == 0)
        return 0;

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!dst || !src) {
        LOG_WARN("ksceKernelStrncpyUserToKernel rejected null caller-process ranges dst={} src={} len={}",
            log_hex(dst.address()), log_hex(src.address()), len);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    const uint64_t address_space_size = uint64_t(std::numeric_limits<Address>::max()) + 1;
    if (uint64_t(dst.address()) + len > address_space_size || uint64_t(src.address()) + len > address_space_size) {
        LOG_WARN("ksceKernelStrncpyUserToKernel rejected overflowing caller-process ranges dst={} src={} len={}",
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
                LOG_WARN("ksceKernelStrncpyUserToKernel rejected caller-process source range src={} len={}",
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
            LOG_WARN("ksceKernelStrncpyUserToKernel rejected caller-process destination range dst={} len={}",
                log_hex(dst.address()), len);
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        }
        offset += chunk_size;
    }
    return static_cast<SceInt32>(copied);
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

EXPORT(int, ksceKernelUserMap) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelVARangeToPAVector) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceKernelVAtoPA) {
    return UNIMPLEMENTED();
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

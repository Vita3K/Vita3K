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

#include "SceSysmem.h"
#include "SceSysmemForDriver.h"
#include "memblock_validation.h"
#include "secondary_memblock.h"

#include <cpu/state.h>
#include <emuenv/state.h>
#include <gxm/state.h>
#include <kernel/memory.h>
#include <kernel/state.h>
#include <kernel/sysmem_state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>

#include <packages/sfo.h>

#include <util/fs.h>
#include <util/string_utils.h>

#include <array>
#include <string>
#include <utility>

#include <util/tracy.h>

#include <algorithm>
TRACY_MODULE_NAME(SceSysmem);

std::string to_debug_str(const MemState &mem, SceKernelMemBlockType type) {
    switch (type) {
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE";
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RX: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_RX";
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_RW";
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW";
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW";
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW: return "SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW";
    default: break;
    }
    return std::to_string(type);
}

struct SceKernelFreeMemorySizeInfo {
    int size; //!< sizeof(SceKernelFreeMemorySizeInfo)
    int size_user; //!< Free memory size for *_USER_RW memory
    int size_cdram; //!< Free memory size for USER_CDRAM_RW memory
    int size_phycont; //!< Free memory size for USER_MAIN_PHYCONT_*_RW memory
};

LIBRARY_INIT(SceSysmem) {
    emuenv.kernel.obj_store.create<SysmemState>();
}

static std::shared_ptr<SecondaryMemblockState> secondary_state(EmuEnvState &emuenv, MemState &mem) {
    return emuenv.kernel.secondary_memblocks(mem, std::make_shared<SecondaryMemblockState>());
}

static bool has_memblock_capabilities(EmuEnvState &emuenv, SceUID pid, const std::array<SceUInt32, 8> &capabilities) {
    std::optional<SceSelfAuthInfo> auth_info;
    for (size_t word = 0; word < capabilities.size(); ++word) {
        for (SceUInt32 bit = 0; bit < 32; ++bit) {
            if ((capabilities[word] & (1U << bit)) == 0)
                continue;
            if (!auth_info)
                auth_info = emuenv.kernel.get_process_self_auth_info(pid);
            if (!auth_info)
                return false;
            const SceUInt32 capability = static_cast<SceUInt32>(word * 32) + bit;
            if ((auth_info->capability.bytes[capability >> 3] & (1U << (~capability & 7))) == 0)
                return false;
        }
    }
    return true;
}

SceInt32 free_secondary_process_memblock(EmuEnvState &emuenv, MemState &mem, SceUID uid, bool vm_only,
    bool use_existing_state) {
    const auto state = use_existing_state ? emuenv.kernel.existing_secondary_memblocks(mem) : secondary_state(emuenv, mem);
    if (!state)
        return SCE_KERNEL_ERROR_ERROR;
    const std::lock_guard<std::mutex> lock(emuenv.gxm.process_states_mutex);
    const auto process = emuenv.gxm.process_states.find(&mem);
    if (process == emuenv.gxm.process_states.end())
        return secondary_free_block(*state, uid, vm_only);
    GxmState &gxm = *process->second;
    const std::scoped_lock gpu_lock(gxm.callback_lock, gxm.gpu_mem_blocks_mutex);
    return secondary_free_block(*state, uid, vm_only, [&](Address base, SceSize size) {
        const uint64_t end = uint64_t(base) + size;
        const auto overlaps = [&](Address address, uint32_t length) {
            return length && uint64_t(address) < end && uint64_t(address) + length > base;
        };
        for (const auto &[address, length] : gxm.context_host_regions) {
            if (overlaps(address, length))
                return true;
        }
        for (const auto &info : gxm.memory_mapped_regions) {
            if (overlaps(info.base, info.size))
                return true;
        }
        return false;
    });
}

SceInt32 allocate_secondary_process_memblock(EmuEnvState &emuenv, MemState &mem, const std::string &name,
    SceKernelMemBlockType type, SceSize size, Address &base) {
    if (emuenv.kernel.is_primary_address_space(mem))
        return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    const MemBlockTypeInfo *info = find_type_info(type);
    if (!info)
        return SCE_KERNEL_ERROR_ILLEGAL_BLOCK_TYPE;
    if (const SceInt32 error = check_user_size(*info, size))
        return error;
    const auto state = secondary_state(emuenv, mem);
    if (!state)
        return SCE_KERNEL_ERROR_ERROR;
    const SceUID uid = secondary_alloc_block(*state, mem, emuenv.kernel.get_next_uid(), name, type, size, 0, false);
    if (uid < 0)
        return uid;
    const std::lock_guard lock(state->mutex);
    const auto block = state->blocks.find(uid);
    if (block == state->blocks.end()) {
        LOG_ERROR("Secondary memblock {} disappeared during allocation", uid);
        return SCE_KERNEL_ERROR_INVALID_UID;
    }
    base = block->second.info.mappedBase.address();
    return uid;
}

// Whether the find and info calls show a block of the type to an app
static bool visible(SceKernelMemBlockType type) {
    switch (type) {
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_L1WBWA_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_DEVICE_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RX:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_GAME_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_NC_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_NC_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW:
        return true;
    default:
        return false;
    }
}

// Whether [addr, addr + size) runs past the end of the address space
static bool wraps(Address addr, SceSize size) {
    return addr + size < addr;
}

static SceInt32 secondary_alloc(EmuEnvState &emuenv, MemState &mem, Ptr<const char> name_ptr,
    SceKernelMemBlockType type, SceSize size, Ptr<const SceKernelAllocMemBlockOpt> opt_ptr, bool vm) {
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity) {
        LOG_ERROR("Cannot allocate secondary memblock without a process identity");
        return SCE_KERNEL_ERROR_ERROR;
    }
    std::string name;
    SceSize alignment = 0;
    std::optional<MemBlockClientInfo> client_info;
    SceKernelAllocMemBlockOpt opt{};
    if (const auto error = secondary_prepare_alloc(mem, name_ptr, type, size, opt_ptr, vm, name, alignment, client_info, opt)) {
        LOG_WARN("Secondary memblock allocation type={} size={} rejected: {}", log_hex(type), size, log_hex(error));
        return error;
    }
    const auto state = secondary_state(emuenv, mem);
    if (!state) {
        LOG_ERROR("Cannot allocate memblock for stopped or unregistered process {}", identity->pid);
        return SCE_KERNEL_ERROR_ERROR;
    }
    std::shared_ptr<SecondarySharedMemBlock> shared_owner;
    std::shared_ptr<SharedMemoryView> owner_view;
    const SceUInt32 access = (type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT;
    if (client_info && memblock_type_can_open(type) && (access & SCE_KERNEL_MEMORY_ACCESS_W)) {
        auto backing = SharedMemory::create(size);
        if (!backing)
            return SCE_KERNEL_ERROR_NO_MEMORY;
        owner_view = backing->map(true);
        if (!owner_view)
            return SCE_KERNEL_ERROR_NO_MEMORY;
        shared_owner = std::make_shared<SecondarySharedMemBlock>();
        shared_owner->name = name;
        shared_owner->type = type;
        shared_owner->size = size;
        shared_owner->client_info = *client_info;
        shared_owner->backing = std::move(backing);
    }
    const auto result = secondary_alloc_block(*state, mem, emuenv.kernel.get_next_uid(), name, type, size, alignment, vm,
        std::move(client_info), {}, nullptr, 0, shared_owner, {}, std::move(owner_view));
    if (result >= 0 && shared_owner) {
        const auto global = emuenv.kernel.obj_store.get<SysmemState>();
        const std::lock_guard lock(global->mutex);
        std::erase_if(global->secondary_shared_blocks, [](const auto &block) { return block.expired(); });
        global->secondary_shared_blocks.emplace_back(shared_owner);
    }
    if (result < 0)
        LOG_WARN("Secondary memblock allocation '{}' type={} size={} failed: {}", name, log_hex(type), size, log_hex(result));
    else
        LOG_TRACE("Process {} allocated memblock '{}' type={} size={} uid={} options={} opt_size={} attr={} raw_open_flags={} raw_capabilities={},{},{},{},{},{},{},{}",
            identity->pid, name, log_hex(type), size, log_hex(result), bool(opt_ptr), log_hex(opt.size), log_hex(opt.attr), log_hex(opt.openFlags),
            log_hex(opt.capabilities[0]), log_hex(opt.capabilities[1]), log_hex(opt.capabilities[2]), log_hex(opt.capabilities[3]),
            log_hex(opt.capabilities[4]), log_hex(opt.capabilities[5]), log_hex(opt.capabilities[6]), log_hex(opt.capabilities[7]));
    return result;
}

EXPORT(SceUID, sceKernelAllocMemBlock, Ptr<const char> pName, SceKernelMemBlockType type, SceSize size, Ptr<const SceKernelAllocMemBlockOpt> optp) {
    TRACY_FUNC(sceKernelAllocMemBlock, pName, type, size, optp);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!emuenv.kernel.is_primary_address_space(mem))
        return secondary_alloc(emuenv, mem, pName, type, size, optp, false);
    // The type and the size are checked before the name is read, and the name before the option
    const MemBlockTypeInfo *info;
    if (const SceInt32 error = check_user_type(type, info))
        return RET_ERROR(error);
    if (const SceInt32 error = check_user_size(*info, size))
        return RET_ERROR(error);
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, 0, name))
        return RET_ERROR(error);
    SceKernelAllocMemBlockOptKernel kernel_opt{};
    if (optp) {
        // The first 0x14 bytes are copied, then the rest of the size the option says. An option of
        // 0x3C is copied as one of 0x40, and its last word is left out after.
        constexpr SceSize SMALL_OPT_SIZE = 0x14;
        SceKernelAllocMemBlockOpt opt{};
        if (!copy_from_guest(emuenv.mem, &opt, optp.address(), SMALL_OPT_SIZE))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        // An app can't choose an address, a physical address or a base block. Shared pages need a base
        // block, so alloc_block refuses them. The option sizes that have the open restriction words take
        // their attribute too.
        constexpr SceUInt32 SMALL_OPT_ATTRS = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN
            | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_PHYPAGE;
        constexpr SceUInt32 OPEN_OPT_ATTRS = SMALL_OPT_ATTRS | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20;
        SceUInt32 allowed_attrs;
        SceSize copy_size = opt.size;
        switch (opt.size) {
        case SMALL_OPT_SIZE:
            allowed_attrs = SMALL_OPT_ATTRS;
            break;
        case 0x38:
            allowed_attrs = OPEN_OPT_ATTRS;
            break;
        case 0x3C:
            copy_size = sizeof(opt);
            [[fallthrough]];
        case 0x40:
            allowed_attrs = OPEN_OPT_ATTRS | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ROUNDUP;
            break;
        default:
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT_SIZE);
        }
        if (!copy_from_guest(emuenv.mem, &opt, optp.address(), copy_size))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        // The last word of the largest option takes only its two clear bits
        if (opt.size == sizeof(SceKernelAllocMemBlockOpt) && opt.extAttr > 3)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        if (opt.attr & ~allowed_attrs)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        kernel_opt.attr = opt.attr;
        kernel_opt.alignment = opt.alignment;
        if (opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20) {
            kernel_opt.openFlags = opt.openFlags;
            std::ranges::copy(opt.capabilities, kernel_opt.capabilities);
        }
        // Only the largest option has the word for the unit the size is rounded up to
        if (opt.size == sizeof(SceKernelAllocMemBlockOpt))
            kernel_opt.roundupUnitSize = opt.unitSize;
    }
    const SceSize alignment = kernel_opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT ? kernel_opt.alignment : 0;
    if (const SceInt32 error = check_user_alignment(*info, alignment))
        return RET_ERROR(error);

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto block = alloc_block(emuenv.mem, *state, name.data(), *info, size, kernel_opt);
    if (!block)
        return RET_ERROR(block.error());
    // A block refused for its name keeps its memory
    if (const SceInt32 error = open_block(emuenv.kernel, *state, *block))
        return RET_ERROR(error);
    return (*block)->uid;
}

EXPORT(SceUID, sceKernelAllocMemBlockForVM, Ptr<const char> pName, SceSize size) {
    TRACY_FUNC(sceKernelAllocMemBlockForVM, pName, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!emuenv.kernel.is_primary_address_space(mem))
        return secondary_alloc(emuenv, mem, pName, SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, size, {}, true);
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, 0, name))
        return RET_ERROR(error);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    std::unique_lock<std::mutex> lock(state->mutex);
    // A size of 0 gets past this, and the allocation fails on it
    if (size % MiB(1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_SIZE);
    if (size > VM_SPACE_SIZE || state->vm_space_used + size > VM_SPACE_SIZE)
        return RET_ERROR(SCE_KERNEL_ERROR_MEMBLOCK_OVERFLOW);
    state->vm_space_used += size;
    lock.unlock();

    const auto block = alloc_block(emuenv.mem, *state, name.data(), *find_type_info(SCE_KERNEL_MEMBLOCK_TYPE_USER_RX), size, {});
    if (block)
        open_block(emuenv.kernel, *state, *block);
    lock.lock();
    // Another thread may have freed the block before the lock
    if (!block || !emuenv.kernel.objects.find<MemBlock>((*block)->uid)) {
        state->vm_space_used -= size;
        return RET_ERROR(block ? SCE_KERNEL_ERROR_INVALID_UID : block.error());
    }
    // With every slot taken the block has none, and sceKernelFreeMemBlockForVM doesn't find it
    if (const auto slot = std::ranges::find(state->vm_blocks, -1, &VmBlock::uid); slot != state->vm_blocks.end())
        *slot = { (*block)->uid, size };
    return (*block)->uid;
}

EXPORT(SceUID, sceKernelAllocUnmapMemBlock, Ptr<const char> pName, SceSize size) {
    TRACY_FUNC(sceKernelAllocUnmapMemBlock, pName, size);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    {
        const std::lock_guard<std::mutex> guard(state->mutex);
        if (state->vm_domain_open)
            return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, 0, name))
        return RET_ERROR(error);
    if (size % MiB(1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_SIZE);
    // The block for code it makes stays unmapped and locked for the app to map
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCheckModelCapability, SceInt32 capability) {
    TRACY_FUNC(sceKernelCheckModelCapability, capability);
    // Only these two capabilities can be asked for, and Vita3K reports neither
    constexpr SceInt32 MODEL_CAPABILITIES[] = { 7, 10 };
    if (!std::ranges::contains(MODEL_CAPABILITIES, capability))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    return 0;
}

EXPORT(int, sceKernelCloseMemBlock, SceUID uid) {
    TRACY_FUNC(sceKernelCloseMemBlock, uid);
    // The free, which also ends an opened block
    return CALL_EXPORT(sceKernelFreeMemBlock, uid);
}

EXPORT(int, sceKernelCloseVMDomain) {
    TRACY_FUNC(sceKernelCloseVMDomain);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);
    if (!state->vm_domain_open)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    state->vm_domain_open = false;
    return SCE_KERNEL_OK;
}

EXPORT(SceUID, sceKernelFindMemBlockByAddr, Address addr, uint32_t size) {
    TRACY_FUNC(sceKernelFindMemBlockByAddr, addr, size);
    if (wraps(addr, size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_valid_addr_len(caller->cpu->mem, addr, std::max(size, 1u)))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const auto state = secondary_state(emuenv, caller->cpu->mem);
        if (!state)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        for (const auto &[uid, block] : state->blocks) {
            const Address base = block.info.mappedBase.address();
            if (size ? base != addr || block.info.mappedSize != size : addr < base || uint64_t(addr) >= uint64_t(base) + block.info.mappedSize)
                continue;
            if (!visible(block.info.type))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
            return uid;
        }
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);
    if (!is_valid_addr_len(emuenv.mem, addr, std::max(size, 1u)))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);
    // Size 0 finds the block that holds addr, any other size only the block that is exactly the range
    const MemBlockRef block = size ? state->find_exact(addr, size) : state->find_containing(addr);
    if (!block)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (!is_visible_type(block->type))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    // A thread's stack and TLS have no UID the app holds
    if (!block->uid)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    return block->uid;
}

EXPORT(int, sceKernelFreeMemBlock, SceUID uid) {
    TRACY_FUNC(sceKernelFreeMemBlock, uid);
    if (uid == -1)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const SceInt32 result = free_secondary_process_memblock(emuenv, caller->cpu->mem, uid, false);
        const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
        LOG_TRACE("Process {} free memblock uid={} result={}", identity ? identity->pid : 0, log_hex(uid), log_hex(result));
        return result < 0 ? RET_ERROR(result) : result;
    }
    return CALL_EXPORT(ksceKernelFreeMemBlock, uid);
}

EXPORT(int, sceKernelFreeMemBlockForVM, SceUID uid) {
    TRACY_FUNC(sceKernelFreeMemBlockForVM, uid);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const SceInt32 result = free_secondary_process_memblock(emuenv, caller->cpu->mem, uid, true);
        return result < 0 ? RET_ERROR(result) : result;
    }
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    {
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const auto slot = std::ranges::find(state->vm_blocks, uid, &VmBlock::uid);
        if (slot == state->vm_blocks.end())
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
        // The UID -1 finds the first free slot, and the size that slot keeps is taken off again
        state->vm_space_used -= slot->size;
        slot->uid = -1;
    }
    return CALL_EXPORT(sceKernelFreeMemBlock, uid);
}

EXPORT(int, sceKernelGetFreeMemorySize, Ptr<SceKernelFreeMemorySizeInfo> out) {
    TRACY_FUNC(sceKernelGetFreeMemorySize, out);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!is_writable_addr_len(mem, out.address(), sizeof(SceKernelFreeMemorySizeInfo)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    SceSize out_size = 0;
    if (!read_guest_memory(mem, out.address(), &out_size, sizeof(out_size)) || out_size != sizeof(SceKernelFreeMemorySizeInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    SceKernelFreeMemorySizeInfo info{};
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const auto state = emuenv.kernel.obj_store.get<SysmemState>();
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        // Whole MiB, and main keeps 2 MiB back from the report even when less is free.
        info.size_user = (free_size(*state, PhyMemPart::Game) & ~(MiB(1) - 1)) - MiB(2);
        info.size_cdram = free_size(*state, PhyMemPart::GameCdram) & ~(MiB(1) - 1);
        info.size_phycont = free_size(*state, PhyMemPart::PhyCont) & ~(MiB(1) - 1);
    } else {
        const auto state = secondary_state(emuenv, mem);
        if (!state)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const auto remaining = [](SceSize limit, uint64_t used) {
            return static_cast<int>(used >= limit ? 0 : limit - used);
        };
        info.size_user = remaining(state->user_memory_limit, state->allocated_user);
        info.size_cdram = remaining(GAME_CDRAM_PART_SIZE, state->allocated_cdram);
        info.size_phycont = remaining(PHYCONT_PART_SIZE, state->allocated_phycont);
    }
    // The caller's size word stays as it is
    if (!write_guest_memory(mem, out.address() + sizeof(SceSize), reinterpret_cast<const uint8_t *>(&info) + sizeof(SceSize), sizeof(info) - sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    return 0;
}

EXPORT(int, sceKernelGetMemBlockBase, SceUID uid, Ptr<Ptr<void>> basep) {
    TRACY_FUNC(sceKernelGetMemBlockBase, uid, basep);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!basep)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const auto state = secondary_state(emuenv, caller->cpu->mem);
        if (!state)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const auto block = state->blocks.find(uid);
        if (block == state->blocks.end())
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
        const Address base = block->second.info.mappedBase.address();
        if (!write_guest_memory(caller->cpu->mem, basep.address(), &base, sizeof(base)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return SCE_KERNEL_OK;
    }
    const auto block = find_block(emuenv.kernel, uid);
    if (!block)
        return RET_ERROR(block.error());
    const Ptr<void> base((*block)->vbase);
    if (!copy_to_guest(caller->cpu->mem, basep.address(), &base, sizeof(base)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

// Writes the info of the block that holds [addr, addr + size) to out, for both info calls
static SceInt32 info_by_range(EmuEnvState &emuenv, MemState &mem, Address addr, SceSize size, Ptr<SceKernelMemBlockInfo> out) {
    if (wraps(addr, size))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    if (!is_valid_addr_len(mem, addr, std::max(size, 1u)))
        return SCE_KERNEL_ERROR_VA2PA_FAULT;
    SceKernelMemBlockInfo info;
    if (!read_guest_memory(mem, out.address(), &info, sizeof(info)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (info.size != sizeof(info))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    if (!emuenv.kernel.is_primary_address_space(mem)) {
        const auto state = secondary_state(emuenv, mem);
        if (!state)
            return SCE_KERNEL_ERROR_ERROR;
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        for (const auto &[uid, block] : state->blocks) {
            const Address base = block.info.mappedBase.address();
            if (addr < base || uint64_t(addr) >= uint64_t(base) + block.info.mappedSize)
                continue;
            if (size > block.info.mappedSize - (addr - base))
                return SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR;
            if (!visible(block.info.type))
                return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
            return write_guest_memory(mem, out.address(), &block.info, sizeof(info)) ? SCE_KERNEL_OK : SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
        }
        return SCE_KERNEL_ERROR_ERROR;
    }

    // Keep the address validation and block lookup under the same lock.
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);
    const MemBlockRef block = state->find_containing(addr);
    if (!block)
        return SCE_KERNEL_ERROR_ERROR;
    if (size > block->size - (addr - block->vbase))
        return SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR;
    if (!is_visible_type(block->type))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    info = block->info();
    if (!write_guest_memory(mem, out.address(), &info, sizeof(info)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return SCE_KERNEL_OK;
}
EXPORT(int, sceKernelGetMemBlockInfoByAddr, Address addr, Ptr<SceKernelMemBlockInfo> info) {
    TRACY_FUNC(sceKernelGetMemBlockInfoByAddr, addr, info);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (const SceInt32 error = info_by_range(emuenv, caller->cpu->mem, addr, 0, info))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetMemBlockInfoByRange, Address addr, SceSize size, Ptr<SceKernelMemBlockInfo> info) {
    TRACY_FUNC(sceKernelGetMemBlockInfoByRange, addr, size, info);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (const SceInt32 error = info_by_range(emuenv, caller->cpu->mem, addr, size, info))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetModel) {
    TRACY_FUNC(sceKernelGetModel);
    return emuenv.cfg.current_config.pstv_mode ? SCE_KERNEL_MODEL_VITATV : SCE_KERNEL_MODEL_VITA;
}

EXPORT(int, sceKernelGetModelForCDialog) {
    TRACY_FUNC(sceKernelGetModelForCDialog);
    return emuenv.cfg.current_config.pstv_mode ? SCE_KERNEL_MODEL_VITATV : SCE_KERNEL_MODEL_VITA;
}

EXPORT(int, sceKernelGetSubbudgetInfo) {
    TRACY_FUNC(sceKernelGetSubbudgetInfo);
    // A retail unit isn't in development mode, which the call checks before its arguments
    return RET_ERROR(SCE_KERNEL_ERROR_ONLY_DEVELOPMENT_MODE);
}

EXPORT(bool, sceKernelIsPSVitaTV) {
    TRACY_FUNC(sceKernelIsPSVitaTV);
    return emuenv.cfg.current_config.pstv_mode;
}

// Memory expansion mode in bits 3..2 of ATTRIBUTE2
static constexpr SceUInt32 MEMORY_EXPANSION_MODE_SHIFT = 2;
static constexpr SceUInt32 MEMORY_EXPANSION_MODE_MASK = 0x3;

// Game memory expansion of each memory expansion mode
static constexpr std::array<SceSize, 4> GAME_GROWTH = { 0, MiB(29), MiB(77), MiB(109) };

// Returns the Game memory expansion from ATTRIBUTE2
static SceSize game_growth(const EmuEnvState &emuenv) {
    std::string attribute2;
    if (!sfo::get_data_by_key(attribute2, emuenv.sfo_handle, "ATTRIBUTE2")) {
        LOG_WARN_ONCE("ATTRIBUTE2 key not found in SFO data.");
        return 0;
    }
    const SceUInt32 attr = string_utils::stoi_def(attribute2, 0, "memory expansion mode");
    return GAME_GROWTH[(attr >> MEMORY_EXPANSION_MODE_SHIFT) & MEMORY_EXPANSION_MODE_MASK];
}

void init_app_memory(EmuEnvState &emuenv) {
    constexpr std::array<std::pair<const char *, const char *>, 2> fonts = { {
        { "SceSysDefaultLtnFont", "ltn0.pvf" },
        { "SceSysDefaultJpnFont", "jpn0.pvf" },
    } };

    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    {
        const std::lock_guard<std::mutex> guard(state->mutex);
        state->game_size = GAME_PART_SIZE + game_growth(emuenv);
    }

    for (const auto &[name, file] : fonts) {
        std::vector<uint8_t> data;
        if (!fs_utils::read_data(emuenv.vita_fs_path / "sa0/data/font/pvf" / file, data) || data.empty()) {
            LOG_WARN("Missing {} for {}, install the firmware font package", file, name);
            continue;
        }

        const MemBlockRef block = alloc_shared_block(emuenv.mem, *state, name, static_cast<SceSize>(data.size()));
        if (!block)
            continue;
        block->counted = false;
        block->client_info.emplace();
        block->client_info->open_flags = SCE_KERNEL_MEMBLOCK_OPEN_RO;
        memcpy(Ptr<uint8_t>(block->vbase).get(emuenv.mem), data.data(), data.size());
        open_block(emuenv.kernel, *state, block);
    }
}

static SceUID open_secondary_shared_memblock(EmuEnvState &emuenv, MemState &mem,
    const std::shared_ptr<SecondaryMemblockState> &process_blocks, SceUID pid, const std::string &name, SceUInt32 flags) {
    const auto global = emuenv.kernel.obj_store.get<SysmemState>();
    std::shared_ptr<SecondarySharedMemBlockLease> lease;
    {
        const std::lock_guard lock(global->mutex);
        std::erase_if(global->secondary_shared_blocks, [](const auto &block) { return block.expired(); });
        for (const auto &weak : global->secondary_shared_blocks) {
            const auto candidate = weak.lock();
            if (candidate && candidate->name == name) {
                lease = SecondarySharedMemBlockLease::acquire(candidate);
                if (lease)
                    break;
            }
        }
    }
    if (!lease) {
        LOG_ERROR("sceKernelOpenMemBlock: process {} cannot find '{}' flags={}", pid, name, log_hex(flags));
        return SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME;
    }
    const auto &base = lease->base;
    const auto access_error = secondary_check_shared_open(*base, flags, [&](const auto &capabilities) {
        return has_memblock_capabilities(emuenv, pid, capabilities);
    });
    if (access_error)
        return access_error;
    if (!process_blocks || flags != SCE_KERNEL_MEMBLOCK_OPEN_RW) {
        LOG_WARN("sceKernelOpenMemBlock: opening secondary shared block '{}' {} is not implemented safely", name,
            process_blocks ? "read-only" : "from the primary process");
        return SCE_ERROR_ERRNO_ENOSYS;
    }
    std::shared_ptr<SharedMemoryView> view = base->backing->map(true);
    if (!view)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    const std::string client_name = ("SceClient:" + name).substr(0, SCE_UID_NAMELEN);
    const auto result = secondary_alloc_block(*process_blocks, mem, emuenv.kernel.get_next_uid(), client_name,
        base->type, base->size, MEMBLOCK_UNIT, false, std::nullopt, {}, nullptr, flags, {}, lease, std::move(view));
    if (result < 0)
        LOG_ERROR("sceKernelOpenMemBlock: failed to map '{}' in process {}: {}", name, pid, log_hex(result));
    else
        LOG_DEBUG("Process {} opened secondary shared memblock '{}' as '{}' uid={}", pid, name, client_name, log_hex(result));
    return result;
}

EXPORT(SceUID, sceKernelOpenMemBlock, Ptr<const char> name_ptr, SceUInt32 flags) {
    TRACY_FUNC(sceKernelOpenMemBlock, name_ptr, flags);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!name_ptr || (flags != MEMBLOCK_OPEN_RO && flags != MEMBLOCK_OPEN_RW))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (emuenv.kernel.is_primary_address_space(mem)) {
        UidName name;
        if (const SceInt32 error = copy_uid_name(mem, name_ptr, 0, name))
            return RET_ERROR(error);
        const auto state = emuenv.kernel.obj_store.get<SysmemState>();
        const auto uid = open_client_block(emuenv.kernel, mem, *state, name.data(), flags);
        return uid ? *uid : RET_ERROR(uid.error());
    }
    std::string name;
    if (!secondary_block_name(mem, name_ptr.address(), name))
        return RET_ERROR(name_ptr ? SCE_KERNEL_ERROR_ILLEGAL_ADDR : SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const auto process_blocks = secondary_state(emuenv, mem);
    if (!process_blocks)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    {
        const std::lock_guard<std::mutex> process_guard(process_blocks->mutex);
        for (const auto &[uid, block] : process_blocks->blocks) {
            if (block.name != name)
                continue;
            if (block.shared_owner)
                break;
            if (!block.client_info || (flags & ~block.client_info->open_flags))
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
            return uid;
        }
    }

    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity) {
        LOG_ERROR("sceKernelOpenMemBlock: caller thread {} has no process identity", thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    MemBlockRef base;
    SceUID base_uid = 0;
    MemBlockClientInfo client_info;
    std::shared_ptr<MemBlockOpenLease> base_lease;
    {
        const std::lock_guard<std::mutex> memblock_lock(state->mutex);
        const auto it = std::ranges::find_if(state->blocks, [&](const auto &block) {
            return strncmp(block.second->name, name.c_str(), SCE_UID_NAMELEN) == 0;
        });
        if (it != state->blocks.end()) {
            base = it->second;
            base_uid = base->uid;
            if (!base->client_info)
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
            client_info = *base->client_info;
            if (flags & ~client_info.open_flags)
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
            if (!memblock_type_can_open(base->type))
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE);
            const SceUInt32 requested_access = SCE_KERNEL_MEMORY_ACCESS_R
                | (flags == SCE_KERNEL_MEMBLOCK_OPEN_RW ? SCE_KERNEL_MEMORY_ACCESS_W : 0U);
            if ((base->info().access & requested_access) != requested_access)
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
            std::shared_ptr<void> writable_alias;
            if (flags == SCE_KERNEL_MEMBLOCK_OPEN_RW) {
                writable_alias = register_writable_memory_alias(emuenv.mem, base->vbase, base->size);
                if (!writable_alias)
                    return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
            base_lease = std::make_shared<MemBlockOpenLease>(base, std::move(writable_alias));
        }
    }

    if (!base) {
        const auto result = open_secondary_shared_memblock(emuenv, mem, process_blocks, identity->pid, name, flags);
        return result < 0 ? RET_ERROR(result) : result;
    }
    if (!has_memblock_capabilities(emuenv, identity->pid, client_info.capabilities))
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    {
        const std::lock_guard<std::mutex> process_guard(process_blocks->mutex);
        for (const auto &[uid, block] : process_blocks->blocks) {
            if (!block.base_lease || block.base_lease->base != base)
                continue;
            if (block.opened_with_flags == flags)
                return uid;
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
        }
    }

    auto *const shared_backing = Ptr<uint8_t>(base->vbase).get(emuenv.mem);
    if (!shared_backing)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::string client_name = ("SceClient:" + name).substr(0, SCE_UID_NAMELEN);
    const SceKernelMemBlockType client_type = flags == SCE_KERNEL_MEMBLOCK_OPEN_RO
        ? static_cast<SceKernelMemBlockType>(static_cast<SceUInt32>(base->type) & ~0x20U)
        : base->type;
    const SceInt32 result = secondary_alloc_block(*process_blocks, mem, emuenv.kernel.get_next_uid(), client_name,
        client_type, base->size, MEMBLOCK_UNIT, false, std::nullopt, std::move(base_lease), shared_backing, flags);
    if (result < 0) {
        LOG_ERROR("sceKernelOpenMemBlock: failed to create client mirror for '{}' in process {}: {}", name, identity->pid, log_hex(result));
        return RET_ERROR(result);
    }
    LOG_DEBUG("Process {} opened memblock '{}' as '{}' uid={}", identity->pid, name, client_name, log_hex(result));
    return result;
}

EXPORT(int, sceKernelOpenVMDomain) {
    TRACY_FUNC(sceKernelOpenVMDomain);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);
    // Blocks for code are always writable here, so the domain is only a state
    if (state->vm_domain_open)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    state->vm_domain_open = true;
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelSyncVMDomain, SceUID block_uid, Address base, uint32_t size) {
    TRACY_FUNC(sceKernelSyncVMDomain, block_uid, base, size);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const auto state = secondary_state(emuenv, caller->cpu->mem);
        if (!state)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_BLOCK_ID);
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const auto block = state->blocks.find(block_uid);
        if (block == state->blocks.end())
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_BLOCK_ID);
        const Address start = block->second.info.mappedBase.address();
        if (base < start || uint64_t(base) + size > uint64_t(start) + block->second.info.mappedSize)
            return RET_ERROR(SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR);
    } else {
        const auto state = emuenv.kernel.obj_store.get<SysmemState>();
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const MemBlockRef block = emuenv.kernel.objects.find<MemBlock>(block_uid);
        if (!block)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_BLOCK_ID);
        const Address offset = base - block->vbase;
        if (offset > block->size || size > block->size - offset)
            return RET_ERROR(SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR);
    }
    // Take the kernel lock after the sysmem lock is released.
    emuenv.kernel.invalidate_jit_cache(caller->cpu->mem, base, size);

    return 0;
}

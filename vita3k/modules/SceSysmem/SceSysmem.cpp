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

#include <emuenv/state.h>
#include <io/state.h>
#include <kernel/memory.h>
#include <kernel/state.h>
#include <kernel/types.h>
#include <mem/functions.h>

#include <packages/sfo.h>

#include <util/fs.h>
#include <util/string_utils.h>

#include <array>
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

struct SceKernelAllocMemBlockOpt {
    SceSize size;
    SceUInt32 attr;
    SceSize alignment;
    SceUInt32 uidBaseBlock;
    Ptr<const char> strBaseBlockName;
    // With SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20, the open flags the block allows and the
    // capabilities an opener must have
    SceUInt32 openFlags;
    SceUInt32 capabilities[8];
    // Only in the largest option
    SceSize roundupUnitSize;
    SceUInt32 extAttr;
};
static_assert(sizeof(SceKernelAllocMemBlockOpt) == 0x40);

struct SceKernelFreeMemorySizeInfo {
    int size; //!< sizeof(SceKernelFreeMemorySizeInfo)
    int size_user; //!< Free memory size for *_USER_RW memory
    int size_cdram; //!< Free memory size for USER_CDRAM_RW memory
    int size_phycont; //!< Free memory size for USER_MAIN_PHYCONT_*_RW memory
};

LIBRARY_INIT(SceSysmem) {
    emuenv.kernel.obj_store.create<SysmemState>();
    emuenv.kernel.obj_store.get<SysmemState>()->objects = &emuenv.kernel.objects;
    // A file descriptor is a UID of the process too
    emuenv.io.on_descriptor_count = [&objects = emuenv.kernel.objects](size_t count) { objects.set_other_uids(count); };
}

// Whether [addr, addr + size) runs past the end of the address space
static bool wraps(Address addr, SceSize size) {
    return addr + size < addr;
}

EXPORT(SceUID, sceKernelAllocMemBlock, Ptr<const char> pName, SceKernelMemBlockType type, SceSize size, Ptr<const SceKernelAllocMemBlockOpt> optp) {
    TRACY_FUNC(sceKernelAllocMemBlock, pName, type, size, optp);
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
            kernel_opt.roundupUnitSize = opt.roundupUnitSize;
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
    // The pages and the blocks are checked together, so a block freed meanwhile isn't half seen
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
    return CALL_EXPORT(ksceKernelFreeMemBlock, uid);
}

EXPORT(int, sceKernelFreeMemBlockForVM, SceUID uid) {
    TRACY_FUNC(sceKernelFreeMemBlockForVM, uid);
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
    // An info the app can't read all of is refused as an argument, and one it may only read can't be
    // written
    if (!is_valid_addr_len(emuenv.mem, out.address(), sizeof(SceKernelFreeMemorySizeInfo)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (out.get(emuenv.mem)->size != sizeof(SceKernelFreeMemorySizeInfo))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!is_writable_addr_len(emuenv.mem, out.address(), sizeof(SceKernelFreeMemorySizeInfo)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceKernelFreeMemorySizeInfo info{};
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    {
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        // Whole MiB, and main keeps 2 MiB back from the report even when less is free
        info.size_user = (free_size(*state, PhyMemPart::Game) & ~(MiB(1) - 1)) - MiB(2);
        info.size_cdram = free_size(*state, PhyMemPart::GameCdram) & ~(MiB(1) - 1);
        info.size_phycont = free_size(*state, PhyMemPart::PhyCont) & ~(MiB(1) - 1);
    }
    // The caller's size word stays as it is
    copy_to_guest(emuenv.mem, out.address() + sizeof(SceSize), reinterpret_cast<const uint8_t *>(&info) + sizeof(SceSize), sizeof(info) - sizeof(SceSize));

    return 0;
}

EXPORT(int, sceKernelGetMemBlockBase, SceUID uid, Ptr<Ptr<void>> basep) {
    TRACY_FUNC(sceKernelGetMemBlockBase, uid, basep);
    if (!basep)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const auto block = find_block(emuenv.kernel, uid);
    if (!block)
        return RET_ERROR(block.error());
    const Ptr<void> base((*block)->vbase);
    if (!copy_to_guest(emuenv.mem, basep.address(), &base, sizeof(base)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

// Writes the info of the block that holds [addr, addr + size) to out, for both info calls
static SceInt32 info_by_range(EmuEnvState &emuenv, Address addr, SceSize size, Ptr<SceKernelMemBlockInfo> out) {
    if (wraps(addr, size))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    // The pages and the blocks are checked together, so a guard page made meanwhile isn't seen mapped
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto guard = std::lock_guard<std::mutex>(state->mutex);
    if (!is_valid_addr_len(emuenv.mem, addr, std::max(size, 1u)))
        return SCE_KERNEL_ERROR_VA2PA_FAULT;
    SceKernelMemBlockInfo info;
    if (!copy_from_guest(emuenv.mem, &info, out.address(), sizeof(info)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (info.size != sizeof(info))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    const MemBlockRef block = state->find_containing(addr);
    if (!block)
        return SCE_KERNEL_ERROR_ERROR;
    if (size > block->size - (addr - block->vbase))
        return SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR;
    if (!is_visible_type(block->type))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    info = block->info();
    if (!copy_to_guest(emuenv.mem, out.address(), &info, sizeof(info)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetMemBlockInfoByAddr, Address addr, Ptr<SceKernelMemBlockInfo> info) {
    TRACY_FUNC(sceKernelGetMemBlockInfoByAddr, addr, info);
    if (const SceInt32 error = info_by_range(emuenv, addr, 0, info))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetMemBlockInfoByRange, Address addr, SceSize size, Ptr<SceKernelMemBlockInfo> info) {
    TRACY_FUNC(sceKernelGetMemBlockInfoByRange, addr, size, info);
    if (const SceInt32 error = info_by_range(emuenv, addr, size, info))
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
        if (const MemBlockRef block = alloc_shared_block(emuenv.mem, *state, name, static_cast<SceSize>(data.size()))) {
            open_block(emuenv.kernel, *state, block);
            memcpy(Ptr<uint8_t>(block->vbase).get(emuenv.mem), data.data(), data.size());
        }
    }
}

EXPORT(SceUID, sceKernelOpenMemBlock, Ptr<const char> pName, SceUInt32 flags) {
    TRACY_FUNC(sceKernelOpenMemBlock, pName, flags);
    if (!pName)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    // The flags are checked before the name is read
    if (flags != MEMBLOCK_OPEN_RO && flags != MEMBLOCK_OPEN_RW)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    UidName name;
    if (const SceInt32 error = copy_uid_name(emuenv.mem, pName, 0, name))
        return RET_ERROR(error);
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto uid = open_client_block(emuenv.kernel, emuenv.mem, *state, name.data(), flags);
    if (!uid)
        return RET_ERROR(uid.error());
    return *uid;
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
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    {
        const auto guard = std::lock_guard<std::mutex>(state->mutex);
        const MemBlockRef block = emuenv.kernel.objects.find<MemBlock>(block_uid);
        if (!block)
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_BLOCK_ID);
        const Address offset = base - block->vbase;
        if (offset > block->size || size > block->size - offset)
            return RET_ERROR(SCE_KERNEL_ERROR_MEMBLOCK_RANGE_ERROR);
    }
    // Every thread drops its old code, and the kernel lock comes after the sysmem one is released
    emuenv.kernel.invalidate_jit_cache(base, size);

    return 0;
}

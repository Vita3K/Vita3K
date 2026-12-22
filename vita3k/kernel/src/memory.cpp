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

#include <kernel/state.h>
#include <mem/functions.h>
#include <util/align.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>

// The rows of the types an app may name, and of USER_RX for the blocks for code
static constexpr MemBlockTypeInfo TYPE_INFOS[] = {
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0x09C08060, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R, 0x09C08040, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_L1WBWA_RW, 0x09C04060, 0x09100081, MiB(128) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_DEVICE_RW, 0x0BB00860, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 0x0DB08060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R, 0x0CB0D040, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, 0x0CB0D050, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x0CB0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, 0x0C80D060, 0x11080101, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_RW, 0x0CA0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_CDIALOG_NC_RW, 0x0DA08060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_GAME_RW, 0x0C50D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_RW, 0x0CF0D060, 0x02500021, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_TOOL_NC_RW, 0x0DF08060, 0x02500021, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 0x0D808060, 0x11080101, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO, 0x0EA0D040, 0x23100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW, 0x0EA0D060, 0x03100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE, 0x0FA08040, 0x23100001, MiB(16) },
    { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE, 0x0FA08060, 0x03100001, MiB(16) },
};

const MemBlockTypeInfo *find_type_info(SceKernelMemBlockType type) {
    for (const MemBlockTypeInfo &info : TYPE_INFOS)
        if (info.type == type)
            return &info;
    return nullptr;
}

// Returns the size a block of the row's type is a multiple of
static SceSize unit_of(const MemBlockTypeInfo &info) {
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return MEMBLOCK_PHYCONT_UNIT;
    if (info.attr & MEMBLOCK_TYPE_ATTR_CDRAM)
        return MEMBLOCK_CDRAM_UNIT;
    return GUEST_PAGE_SIZE;
}

bool is_visible_type(SceKernelMemBlockType type) {
    const MemBlockTypeInfo *info = find_type_info(type);
    return info && (info->attr & MEMBLOCK_TYPE_ATTR_VISIBLE);
}

SceInt32 check_user_type(SceKernelMemBlockType type, const MemBlockTypeInfo *&info) {
    info = find_type_info(type);
    // USER_RX blocks are only for code, which has its own call
    if (!info || type == SCE_KERNEL_MEMBLOCK_TYPE_USER_RX)
        return type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RX_UNCACHE ? SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE : SCE_KERNEL_ERROR_ILLEGAL_BLOCK_TYPE;
    return info->attr & MEMBLOCK_TYPE_ATTR_TOOL_ONLY ? SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE : 0;
}

SceInt32 check_user_size(const MemBlockTypeInfo &info, SceSize size) {
    if (size == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    if (size % unit_of(info) == 0)
        return 0;
    if (info.attr & MEMBLOCK_TYPE_ATTR_CDRAM)
        return SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM;
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    return SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_SIZE;
}

SceInt32 check_user_alignment(const MemBlockTypeInfo &info, SceSize alignment) {
    // 0 asks for no alignment, which every type takes
    if (alignment == 0)
        return 0;
    if (!std::has_single_bit(alignment))
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    // A section takes only an alignment under a page
    if (info.attr & MEMBLOCK_TYPE_ATTR_SECTION)
        return alignment >= GUEST_PAGE_SIZE ? SCE_KERNEL_ERROR_INVALID_ARGUMENT : 0;
    if ((info.attr & MEMBLOCK_TYPE_ATTR_CDRAM) && alignment >= GUEST_PAGE_SIZE && alignment < MEMBLOCK_CDRAM_UNIT)
        return SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM;
    return alignment > info.max_alignment ? SCE_KERNEL_ERROR_INVALID_ARGUMENT : 0;
}

// A range of addresses blocks go in
struct MemPartition {
    Address base;
    SceSize size;
};

// The user partitions by their index, empty for those no block goes in
static constexpr auto USER_PARTITIONS = [] {
    std::array<MemPartition, 16> partitions{};
    partitions[SCE_KERNEL_USER_CDRAM] = { USER_CDRAM_BASE, MiB(128) };
    partitions[SCE_KERNEL_USER_SHARED] = { USER_SHARED_BASE, MiB(256) };
    partitions[SCE_KERNEL_USER_IO] = { USER_IO_BASE, MiB(16) };
    partitions[SCE_KERNEL_USER_MAIN] = { USER_MAIN_BASE, USER_MAIN_SIZE };
    partitions[SCE_KERNEL_USER_UNCACHE] = { USER_UNCACHE_BASE, MiB(256) };
    partitions[SCE_KERNEL_USER_CDIALOG] = { USER_CDIALOG_BASE, MiB(256) };
    partitions[SCE_KERNEL_USER_CDIALOG_NC] = { USER_CDIALOG_NC_BASE, MiB(128) };
    return partitions;
}();

// Returns the partition blocks of the row's type go in
static const MemPartition &partition_of(const MemBlockTypeInfo &info) {
    return USER_PARTITIONS[(info.code >> MEMBLOCK_CODE_PARTITION_INDEX_SHIFT) & 0xF];
}

// Returns the part blocks of the row's type are charged to
static PhyMemPart part_of(const MemBlockTypeInfo &info) {
    switch ((info.code >> MEMBLOCK_CODE_PHYMEMPART_SHIFT) & 0xF) {
    case SCE_PHYMEMPART_GAME_RW:
    case SCE_PHYMEMPART_GAME:
        return PhyMemPart::Game;
    case SCE_PHYMEMPART_PHYCONT:
        return PhyMemPart::PhyCont;
    case SCE_PHYMEMPART_GAME_CDIALOG:
        return PhyMemPart::GameCDialog;
    case SCE_PHYMEMPART_GAME_CDRAM:
        return PhyMemPart::GameCdram;
    default:
        return PhyMemPart::Other;
    }
}

SceKernelMemBlockInfo MemBlock::info() const {
    SceKernelMemBlockInfo info{};
    info.size = sizeof(info);
    info.mappedBase = Ptr<void>(mapped_base());
    info.mappedSize = mapped_size();
    // The normal memory type bits of the memory attributes, and an app's read and write access
    info.memoryType = ((type & MEMBLOCK_TYPE_MEMORY_ATTR_MASK) >> MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT) & SCE_KERNEL_MEMORY_TYPE_NORMAL;
    info.access = ((type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT) & (SCE_KERNEL_MEMORY_ACCESS_R | SCE_KERNEL_MEMORY_ACCESS_W);
    info.type = type;
    return info;
}

// The bytes a block of size bytes takes from its part. A physically contiguous run of main memory
// takes the next power of two under 1 MiB, and the next whole MiB from there. CDRAM takes the size.
static SceSize charge_size(PhyMemPart part, bool phycont, SceSize size) {
    if (!phycont || part == PhyMemPart::GameCdram)
        return size;
    return size < MiB(1) ? std::bit_ceil(size) : align(size, MiB(1));
}

SceSize MemBlock::charged_size() const {
    return charge_size(part, attr & MEMBLOCK_ATTR_PHYCONT, mapped_size());
}

// Lists a block over pages the caller took and charges it to its part, with the state's mutex held
static void list_block(SysmemState &state, const MemBlockRef &block) {
    state.blocks.emplace(block->vbase, block);
    state.part_used[static_cast<size_t>(block->part)] += block->charged_size();
}

// Sets or clears the GameCdram units of the range at base
static void set_cdram_units(SysmemState &state, Address base, SceSize size, bool held) {
    const SceSize first = (base - GAME_CDRAM_VBASE) / MEMBLOCK_CDRAM_UNIT;
    for (SceSize unit = first; unit < first + size / MEMBLOCK_CDRAM_UNIT; unit++)
        state.game_cdram_units[unit] = held;
}

// Takes the GameCdram units of a CDRAM block at fixed_base, or else the first free run of them at a
// physical multiple of alignment, and the range they are seen at
static std::expected<Address, SceInt32> place_cdram_block(SysmemState &state, MemState &mem, std::string_view name, SceSize size, SceSize alignment, Address fixed_base) {
    // Only whole units can be taken
    if (size % MEMBLOCK_CDRAM_UNIT)
        return std::unexpected(SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM);
    const SceSize count = size / MEMBLOCK_CDRAM_UNIT;
    // The part starts on a multiple of every alignment, so a physical multiple is one from its start
    const SceSize step = alignment / MEMBLOCK_CDRAM_UNIT;
    SceSize first = 0;
    SceSize last = 0;
    if (fixed_base) {
        const Address offset = fixed_base - GAME_CDRAM_VBASE;
        if (offset >= GAME_CDRAM_PART_SIZE || count > GAME_CDRAM_UNITS - offset / MEMBLOCK_CDRAM_UNIT)
            return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);
        first = offset / MEMBLOCK_CDRAM_UNIT;
        last = first;
    } else {
        if (count > GAME_CDRAM_UNITS)
            return std::unexpected(SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM);
        last = GAME_CDRAM_UNITS - count;
    }
    for (; first <= last; first += step) {
        SceSize free_units = 0;
        while (free_units < count && !state.game_cdram_units[first + free_units])
            free_units++;
        if (free_units < count)
            continue;
        const Address base = allocate_at(mem, GAME_CDRAM_VBASE + first * MEMBLOCK_CDRAM_UNIT, size, name);
        if (!base)
            return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);
        set_cdram_units(state, base, size, true);
        return base;
    }
    return std::unexpected(fixed_base ? SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS : SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM);
}

// What a kernel call may do for the app with the pages of a block of the type. A type with no write
// access is read only, also a block for code with the VM domain open. The host keeps the pages
// writable, so the app's own code still writes a block for code.
static MemPerm guest_perm(SceUInt32 type) {
    const SceUInt32 access = (type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT;
    return access & SCE_KERNEL_MEMORY_ACCESS_W ? MemPerm::ReadWrite : MemPerm::ReadOnly;
}

// Takes the range of a block of the row's type at fixed_base, or else at the lowest address of its
// partition that is a multiple of alignment and of the biggest power of two in its size, up to 1 MiB,
// when its part has charge bytes free, with the state's mutex held
static std::expected<Address, SceInt32> place_block(SysmemState &state, MemState &mem, std::string_view name, const MemBlockTypeInfo &info, SceSize size, SceSize alignment, Address fixed_base, SceSize charge) {
    const PhyMemPart part = part_of(info);
    const bool has_pages = part == PhyMemPart::Other || charge <= free_size(state, part);
    // The CDRAM units are counted before anything else
    const bool cdram = info.attr & MEMBLOCK_TYPE_ATTR_CDRAM;
    if (cdram && !has_pages)
        return std::unexpected(SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE_CDRAM);
    const SceSize unit = unit_of(info);
    if (!size || fixed_base % unit || alignment > info.max_alignment)
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (cdram)
        return place_cdram_block(state, mem, name, size, std::max(alignment, unit), fixed_base);
    MemPartition range = partition_of(info);
    if (fixed_base) {
        const Address offset = fixed_base - range.base;
        if (offset >= range.size || size > range.size - offset)
            return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);
        // The block fits only when all of its own range is free
        range = { fixed_base, size };
        alignment = unit;
    } else
        alignment = std::max({ alignment, unit, std::min(std::bit_floor(size), MEMBLOCK_SIZE_MAX_ALIGNMENT) });
    const Address end = range.base + range.size;
    const std::lock_guard<std::mutex> lock(mem.mutex);
    for (Address from = range.base; from < end;) {
        const auto [run, run_size] = free_range_locked(mem, from, end);
        if (!run_size)
            break;
        from = run + run_size;
        const SceSize pad = align(run, alignment) - run;
        // The size and the pad add up in 32 bits, so a size near 4 GiB wraps and fits a run too small for it
        const SceSize needed = size + pad;
        if (needed > run_size)
            continue;
        if (needed < size || !has_pages)
            return std::unexpected(SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE);
        return allocate_at_locked(mem, run + pad, size, name);
    }
    return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);
}

std::expected<MemBlockRef, SceInt32> alloc_block(MemState &mem, SysmemState &state, std::string_view name, const MemBlockTypeInfo &info, SceSize size, const SceKernelAllocMemBlockOptKernel &opt) {
    const Address fixed_base = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE ? opt.vbase.address() : 0;
    SceSize alignment = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT ? opt.alignment : 0;
    const SceSize extra_low = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW ? opt.extraLow : 0;
    const SceSize extra_high = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_HIGH ? opt.extraHigh : 0;
    // Shared pages with no base block, the open restriction words on a block that can't be opened and a
    // roundup unit other than 4 KiB, 64 KiB, 1 MiB or 16 MiB are refused
    constexpr SceSize UNITS[] = { KiB(4), KiB(64), MiB(1), MiB(16) };
    const bool refused = ((opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_PHYPAGE) && !(opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_BASE))
        || ((opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20) && !(opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN))
        || ((opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ROUNDUP) && !std::ranges::contains(UNITS, opt.roundupUnitSize));
    const bool cdram = info.attr & MEMBLOCK_TYPE_ATTR_CDRAM;
    if (refused && !cdram)
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    // The size is rounded up to the unit, and the block is aligned to it
    if (!refused && (opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ROUNDUP)) {
        size = align(size, opt.roundupUnitSize);
        alignment = std::max(alignment, opt.roundupUnitSize);
    }
    const PhyMemPart part = part_of(info);
    const bool phycont = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT;
    const std::lock_guard<std::mutex> guard(state.mutex);
    // A block takes its size from its part, but for its extra bytes
    const SceSize mapped_size = size - extra_low - extra_high;
    const SceSize charge = charge_size(part, phycont, mapped_size);
    const auto base = place_block(state, mem, name, info, size, alignment, fixed_base, charge);
    if (!base)
        return std::unexpected(base.error());
    // A CDRAM block takes its units before its options are checked, and a refused one leaks them. Vita3K
    // keeps this leak on purpose, since an app sees it: the free CDRAM size stays lower by the block's
    // size until the process ends. The units stay taken and charged, and only the range is freed.
    if (refused) {
        deallocate(mem, *base);
        state.part_used[static_cast<size_t>(part)] += size;
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    // The extra bytes stay with no pages for the app
    map_to_guest(mem, *base + extra_low, mapped_size, guest_perm(info.type));
    const MemBlockRef block = MemBlockRef::make(name, info.type, part, *base, size, extra_low, extra_high);
    if (phycont)
        block->attr |= MEMBLOCK_ATTR_PHYCONT;
    block->openable = opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN;
    // An openable block without the open restriction words allows both open flags
    if (opt.attr & SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20) {
        block->open_flags = opt.openFlags;
        std::ranges::copy(opt.capabilities, block->capabilities.begin());
    } else if (block->openable) {
        block->open_flags = MEMBLOCK_OPEN_RW;
    }
    list_block(state, block);
    return block;
}

std::expected<MemBlockRef, SceInt32> reserve_block(MemState &mem, SysmemState &state, std::string_view name, const MemBlockTypeInfo &info, SceSize size, Address fixed_base) {
    const std::lock_guard<std::mutex> guard(state.mutex);
    const auto base = place_block(state, mem, name, info, size, 0, fixed_base, 0);
    if (!base)
        return std::unexpected(base.error());
    map_to_guest(mem, *base, size, guest_perm(info.type));
    const MemBlockRef block = MemBlockRef::make(name, info.type, part_of(info), *base, size, 0, 0);
    list_block(state, block);
    return block;
}

MemBlockRef alloc_shared_block(MemState &mem, SysmemState &state, std::string_view name, SceSize size) {
    const MemPartition &partition = USER_PARTITIONS[SCE_KERNEL_USER_SHARED];
    size = align(size, GUEST_PAGE_SIZE);
    const std::lock_guard<std::mutex> guard(state.mutex);
    const Address base = allocate(mem, partition.base, partition.size, size, GUEST_PAGE_SIZE, name);
    if (!base)
        return nullptr;
    map_to_guest(mem, base, size, MemPerm::ReadOnly);
    const MemBlockRef block = MemBlockRef::make(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R, PhyMemPart::Other, base, size, 0, 0);
    // An app opens it by its name
    block->openable = true;
    block->open_flags = MEMBLOCK_OPEN_RW;
    list_block(state, block);
    return block;
}

SceInt32 open_block(KernelState &kernel, SysmemState &state, const MemBlockRef &block) {
    // Under the state's mutex, so a lookup sees the block with its UID or without it
    const std::lock_guard<std::mutex> guard(state.mutex);
    if (block->openable && state.held_names.contains(block->name))
        return SCE_KERNEL_ERROR_DUPLICATE_NAME;
    const SceUID uid = kernel.objects.add(block, kernel.get_next_uid());
    return uid < 0 ? uid : 0;
}

// Whether the app holds a capability a block asks of its openers. Only capabilities 1 and 0x85 can be
// checked, so an open that asks for any other one is refused.
static bool has_open_capability(const KernelState &kernel, unsigned int bit) {
    if (bit != 1 && bit != 0x85)
        return false;
    return kernel.self_auth_info && has_self_capability(*kernel.self_auth_info, bit);
}

std::expected<SceUID, SceInt32> open_client_block(KernelState &kernel, MemState &mem, SysmemState &state, std::string_view name, SceUInt32 flags) {
    // Under the state's mutex, so the original keeps its UID until the opened block has one
    const std::lock_guard<std::mutex> guard(state.mutex);
    const Ref<KernelObject> object = kernel.objects.find_openable(name);
    if (!object)
        return std::unexpected(SCE_KERNEL_ERROR_UID_CANNOT_FIND_BY_NAME);
    const MemBlockRef original = ref_cast<MemBlock>(object);
    if (!original)
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    for (unsigned int word = 0; word < original->capabilities.size(); word++) {
        for (SceUInt32 mask = original->capabilities[word]; mask; mask &= mask - 1) {
            if (!has_open_capability(kernel, word * 32 + std::countr_zero(mask)))
                return std::unexpected(SCE_ERROR_ERRNO_ENOSYS);
        }
    }
    if (flags & ~original->open_flags)
        return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
    SceUInt32 type = original->type;
    switch (original->type) {
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RW_UNCACHE:
        if (flags == MEMBLOCK_OPEN_RO)
            type &= ~(SCE_KERNEL_MEMORY_ACCESS_W << MEMBLOCK_TYPE_USER_ACCESS_SHIFT);
        break;
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_R:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO:
    case SCE_KERNEL_MEMBLOCK_TYPE_USER_CDIALOG_RO_UNCACHE:
        if (flags != MEMBLOCK_OPEN_RO)
            return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_PERMISSION);
        break;
    default:
        return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE);
    }
    // USER_RW_UNCACHE without the write access is no type
    const MemBlockTypeInfo *info = find_type_info(static_cast<SceKernelMemBlockType>(type));
    if (!info)
        return std::unexpected(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE);
    // The address of a CDRAM block comes from its physical address, where the original is
    if (info->attr & MEMBLOCK_TYPE_ATTR_CDRAM)
        return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);

    char client_name[SCE_UID_NAMELEN + 1];
    const auto name_end = fmt::format_to_n(client_name, SCE_UID_NAMELEN, "SceClient:{}", name).out;
    const std::string_view client_view(client_name, name_end);
    if (!can_share_pages(mem)) {
        const MemBlockRef client = MemBlockRef::make(client_view, info->type, PhyMemPart::Other, original->vbase, original->size, original->extra_low, original->extra_high);
        return kernel.objects.add(client, kernel.get_next_uid());
    }
    // The opened block takes the host pages that hold the original's range at the same offset into
    // a host page, at the lowest address of the partition aligned like a new block of its size
    const Address host_page = mem.host_page_size;
    const Address span_start = align_down(original->vbase, host_page);
    const auto span = static_cast<SceSize>(align(static_cast<uint64_t>(original->vbase) + original->size, static_cast<uint64_t>(host_page)) - span_start);
    const SceSize alignment = std::max({ static_cast<SceSize>(host_page), unit_of(*info), std::min(std::bit_floor(original->size), MEMBLOCK_SIZE_MAX_ALIGNMENT) });
    const MemPartition &partition = partition_of(*info);
    const Address pages_base = allocate(mem, partition.base, partition.size, span, alignment, client_view);
    if (!pages_base)
        return std::unexpected(SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS);
    const Address vbase = pages_base + (original->vbase - span_start);
    if (!share_pages(mem, original->vbase, vbase, original->size)) {
        deallocate(mem, pages_base);
        return std::unexpected(SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE);
    }
    const MemBlockRef client = MemBlockRef::make(client_view, info->type, PhyMemPart::Other, vbase, original->size, original->extra_low, original->extra_high);
    client->pages_base = pages_base;
    client->origin = original.get();
    if (const auto slot = std::ranges::find(original->alias_slots, nullptr); slot != original->alias_slots.end()) {
        client->alias_slot = static_cast<int>(slot - original->alias_slots.begin());
        *slot = client.get();
    }
    original->alias_live++;
    map_to_guest(mem, client->mapped_base(), client->mapped_size(), guest_perm(info->type));
    const SceUID uid = kernel.objects.add(client, kernel.get_next_uid());
    if (uid < 0) {
        deallocate(mem, pages_base);
        return uid;
    }
    list_block(state, client);
    return uid;
}

// Whether the block is the one listed at its base, with the state's mutex held. That is a block with
// pages of its own that wasn't freed yet, so not an opened block.
static bool is_listed(const SysmemState &state, const MemBlock &block) {
    const auto it = state.blocks.find(block.vbase);
    return it != state.blocks.end() && it->second.get() == &block;
}

// Takes the original's memory away from the opened blocks in as many slots of its list as it has
// opened blocks, and ends the list, with the state's mutex held. The opened blocks keep their range.
static void release_clients(MemState &mem, SysmemState &state, MemBlock &original) {
    const SceUInt32 walked = std::min<SceUInt32>(original.alias_live, original.alias_slots.size());
    for (SceUInt32 slot = 0; slot < walked; slot++) {
        if (const MemBlock *const client = original.alias_slots[slot])
            unmap_from_guest(mem, client->mapped_base(), client->mapped_size());
    }
    for (const auto &[base, client] : state.blocks) {
        if (client->origin == &original)
            client->origin = nullptr;
    }
    original.alias_slots.fill(nullptr);
    original.alias_live = 0;
}

// Frees a listed block's pages and gives back what it took, with the state's mutex held
static void unlist_block(MemState &mem, SysmemState &state, const MemBlockRef &block) {
    if (!is_listed(state, *block))
        return;
    state.blocks.erase(block->vbase);
    deallocate(mem, block->pages_base);
    // An opened block leaves its original's list
    if (MemBlock *const origin = block->origin) {
        if (block->alias_slot >= 0)
            origin->alias_slots[block->alias_slot] = nullptr;
        origin->alias_live--;
        block->origin = nullptr;
    }
    // An original's opened blocks don't show its memory anymore
    if (block->alias_live)
        release_clients(mem, state, *block);
    if (block->vbase - GAME_CDRAM_VBASE < GAME_CDRAM_PART_SIZE)
        set_cdram_units(state, block->vbase, block->size, false);
    state.part_used[static_cast<size_t>(block->part)] -= block->charged_size();
}

MemBlockLock::~MemBlockLock() {
    // Moved from
    if (!ref)
        return;
    const std::lock_guard<std::mutex> guard(ref->mutex);
    assert(ref->lock_ref);
    ref->lock_ref--;
}

std::expected<MemBlockLock, SceInt32> lock_block(KernelState &kernel, SceUID uid) {
    auto block = find_block(kernel, uid);
    if (!block)
        return std::unexpected(block.error());
    const std::lock_guard<std::mutex> guard((*block)->mutex);
    // A free since the find took the UID
    if ((*block)->uid != uid)
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_UID);
    (*block)->lock_ref++;
    return MemBlockLock(std::move(*block));
}

std::optional<MemBlockLock> lock_block_at(SysmemState &state, Address addr) {
    MemBlockRef block;
    {
        const std::lock_guard<std::mutex> guard(state.mutex);
        block = state.find_containing(addr);
    }
    if (!block)
        return std::nullopt;
    const std::lock_guard<std::mutex> block_guard(block->mutex);
    const std::lock_guard<std::mutex> guard(state.mutex);
    // A free since the find took the block
    if (state.find_containing(addr) != block)
        return std::nullopt;
    block->lock_ref++;
    return MemBlockLock(std::move(block));
}

bool is_executable_range(SysmemState &state, Address addr, SceSize size) {
    const Address last = addr + size - 1;
    // Nothing, or past the end of the address space
    if (!size || last < addr)
        return false;
    // The map, the unmap and the free of a block hold the state's mutex too, so the blocks of the
    // range are all seen as they are at one time
    const std::lock_guard<std::mutex> guard(state.mutex);
    // Each block that holds a part of the range, from its start
    for (Address cur = addr;;) {
        const MemBlockRef block = state.find_containing(cur);
        if (!block || cur - block->mapped_base() >= block->mapped_size() || !(block->attr & MEMBLOCK_ATTR_MAPPED))
            return false;
        const SceUInt32 access = (block->type & MEMBLOCK_TYPE_USER_ACCESS_MASK) >> MEMBLOCK_TYPE_USER_ACCESS_SHIFT;
        if (access != (SCE_KERNEL_MEMORY_ACCESS_R | SCE_KERNEL_MEMORY_ACCESS_X))
            return false;
        // The mapped bytes of the block from cur on, the rest of the range goes on in the next block
        const SceSize left = block->mapped_size() - (cur - block->mapped_base());
        if (last - cur < left)
            return true;
        cur += left;
    }
}

void unmap_block(KernelState &kernel, MemState &mem, SysmemState &state, const MemBlockLock &lock) {
    MemBlock &block = *lock.block();
    {
        const std::lock_guard<std::mutex> block_guard(block.mutex);
        // The lookups by address check the pages and the blocks together
        const std::lock_guard<std::mutex> guard(state.mutex);
        if (!(block.attr & MEMBLOCK_ATTR_MAPPED))
            return;
        // The pages at the address of an opened block are its original's, and they stay
        if (is_listed(state, block))
            unmap_from_guest(mem, block.mapped_base(), block.mapped_size());
        block.attr &= ~MEMBLOCK_ATTR_MAPPED;
    }
    // A thread that ran code from the block doesn't keep it
    kernel.invalidate_jit_cache(block.mapped_base(), block.mapped_size());
}

void map_block(MemState &mem, SysmemState &state, const MemBlockLock &lock) {
    MemBlock &block = *lock.block();
    const std::lock_guard<std::mutex> block_guard(block.mutex);
    const std::lock_guard<std::mutex> guard(state.mutex);
    // A block the app freed stays unmapped
    if (!block.uid || (block.attr & MEMBLOCK_ATTR_MAPPED))
        return;
    if (is_listed(state, block))
        map_to_guest(mem, block.mapped_base(), block.mapped_size(), guest_perm(block.type));
    block.attr |= MEMBLOCK_ATTR_MAPPED;
}

void free_block(MemState &mem, SysmemState &state, const MemBlockRef &block) {
    const std::lock_guard<std::mutex> block_guard(block->mutex);
    if (block->lock_ref)
        return;
    const std::lock_guard<std::mutex> guard(state.mutex);
    unlist_block(mem, state, block);
}

SceInt32 charge_part(SysmemState &state, PhyMemPart part, SceSize size) {
    const std::lock_guard<std::mutex> guard(state.mutex);
    if (size > free_size(state, part))
        return SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE;
    state.part_used[static_cast<size_t>(part)] += size;
    return 0;
}

void uncharge_part(SysmemState &state, PhyMemPart part, SceSize size) {
    const std::lock_guard<std::mutex> guard(state.mutex);
    state.part_used[static_cast<size_t>(part)] -= size;
}

SceInt32 free_block_by_uid(KernelState &kernel, MemState &mem, SysmemState &state, SceUID uid, SceUID thread_id) {
    const auto block = find_block(kernel, uid);
    if (!block)
        return block.error();
    {
        const std::lock_guard<std::mutex> block_guard((*block)->mutex);
        const std::lock_guard<std::mutex> guard(state.mutex);
        // Another thread freed it first
        if (!kernel.objects.remove<MemBlock>(uid, thread_id))
            return SCE_KERNEL_ERROR_INVALID_UID;
        // The app's UID goes even when a lock ref keeps the block, and so does the memory of the
        // blocks opened from it
        (*block)->uid = 0;
        if ((*block)->alias_live)
            release_clients(mem, state, **block);
        if ((*block)->lock_ref) {
            if ((*block)->openable)
                state.held_names.emplace((*block)->name);
            return SCE_KERNEL_ERROR_BLOCK_IN_USE;
        }
        unlist_block(mem, state, *block);
    }
    // A thread that ran code from the block doesn't keep it
    kernel.invalidate_jit_cache((*block)->mapped_base(), (*block)->mapped_size());
    return 0;
}

// The UID table of a process takes a 4 KiB page of the Game part for each 128 UIDs, as many pages as
// the most UIDs it held at once need, and gives none back. It holds the UIDs the app starts with
// before the app makes any: with those, its second page comes with the 129th.
constexpr size_t UID_TABLE_PAGE_ENTRIES = 128;
constexpr size_t UID_TABLE_START_ENTRIES = 107;

SceSize uid_table_charge(const SysmemState &state) {
    if (!state.objects)
        return 0;
    const auto pages = [](size_t entries) { return (entries + UID_TABLE_PAGE_ENTRIES - 1) / UID_TABLE_PAGE_ENTRIES; };
    const size_t peak = state.objects->peak.load(std::memory_order_relaxed);
    return static_cast<SceSize>((pages(UID_TABLE_START_ENTRIES + peak) - pages(UID_TABLE_START_ENTRIES)) * KiB(4));
}

// The kernel objects of a process live in a heap that takes 4 KiB pages of the Game part as the most
// bytes its objects of a size took at once grow, and gives none back. A deleted object's bytes go
// to the next object of its size instead.
SceSize object_heap_charge(const SysmemState &state) {
    if (!state.objects)
        return 0;
    return static_cast<SceSize>(state.objects->heap_pages() * KiB(4));
}

SceSize free_size(const SysmemState &state, PhyMemPart part) {
    SceSize size = 0;
    switch (part) {
    case PhyMemPart::Game:
        size = state.game_size;
        break;
    case PhyMemPart::PhyCont:
        size = PHYCONT_PART_SIZE;
        break;
    case PhyMemPart::GameCdram:
        size = GAME_CDRAM_PART_SIZE;
        break;
    case PhyMemPart::GameCDialog:
        size = GAME_CDIALOG_PART_SIZE;
        break;
    default:
        break;
    }
    SceSize used = state.part_used[static_cast<size_t>(part)];
    if (part == PhyMemPart::Game)
        used += uid_table_charge(state) + object_heap_charge(state);
    return used < size ? size - used : 0;
}

std::expected<MemBlockRef, SceInt32> find_block(KernelState &kernel, SceUID uid) {
    if (MemBlockRef block = kernel.objects.find<MemBlock>(uid))
        return block;
    if (kernel.objects.find(uid))
        return std::unexpected(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    return std::unexpected(SCE_KERNEL_ERROR_INVALID_UID);
}

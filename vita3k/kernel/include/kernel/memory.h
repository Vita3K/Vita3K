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

#pragma once

#include <kernel/kernel_object.h>
#include <kernel/types.h>

#include <mem/ptr.h>
#include <mem/util.h>

struct MemState;

#include <array>
#include <atomic>
#include <bitset>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct KernelState;
struct MemState;
struct MemBlockOpenLease;
struct SecondarySharedMemBlock;
struct SecondaryMemblockState;

struct KernelHeapSegment {
    Address backing;
    Address space;
    SceSize size;
    bool owns_backing = true;
};

struct KernelHeap {
    MemState *mem;
    SceSize initial_size;
    SceSize max_size;
    bool has_max_size;
    bool auto_extend;
    std::string name;
    std::vector<KernelHeapSegment> segments;
    std::shared_ptr<MemBlockOpenLease> memblock_lease;
};

struct MemBlockClientInfo {
    SceUInt32 open_flags = 0;
    std::array<SceUInt32, 8> capabilities{};
};

// Fields of a memory block type code
// The memory attributes of its pages, from the ARM TEX, C and B bits, which the info calls report the
// SCE_KERNEL_MEMORY_TYPE_NORMAL bits of as the memory type
constexpr SceUInt32 MEMBLOCK_TYPE_MEMORY_ATTR_MASK = 0x0000FF00;
constexpr SceUInt32 MEMBLOCK_TYPE_MEMORY_ATTR_SHIFT = 8;
// What an app may do with it, which the info calls report as the access
constexpr SceUInt32 MEMBLOCK_TYPE_USER_ACCESS_MASK = 0x000000F0;
constexpr SceUInt32 MEMBLOCK_TYPE_USER_ACCESS_SHIFT = 4;

// The access bits of a block, which the info calls report without execute
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_R = 0x04;
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_W = 0x02;
constexpr SceUInt32 SCE_KERNEL_MEMORY_ACCESS_X = 0x01;

// CDRAM and physically contiguous blocks have their own units. Other blocks use GUEST_PAGE_SIZE. The
// size and the base of an app's block are multiples of its unit.
constexpr SceSize MEMBLOCK_CDRAM_UNIT = KiB(256);
constexpr SceSize MEMBLOCK_PHYCONT_UNIT = MiB(1);
constexpr SceSize MEMBLOCK_UNIT = KiB(4);

// The most alignment a block gets from its size
constexpr SceSize MEMBLOCK_SIZE_MAX_ALIGNMENT = MiB(1);

// Fields of the code a memory block type stands for
// The index of the user partition its blocks go in
constexpr SceUInt32 MEMBLOCK_CODE_PARTITION_INDEX_SHIFT = 24;
// The slot of the physical part its pages come from
constexpr SceUInt32 MEMBLOCK_CODE_PHYMEMPART_SHIFT = 20;

// The index of a user partition in a code
enum UserPartitionIndex : SceUInt32 {
    SCE_KERNEL_USER_CDRAM = 9,
    SCE_KERNEL_USER_SHARED = 10,
    SCE_KERNEL_USER_IO = 11,
    SCE_KERNEL_USER_MAIN = 12,
    SCE_KERNEL_USER_UNCACHE = 13,
    SCE_KERNEL_USER_CDIALOG = 14,
    SCE_KERNEL_USER_CDIALOG_NC = 15,
};

// The slot of a physical part in a code
enum PhyMemPartSlot : SceUInt32 {
    // No physical part
    SCE_PHYMEMPART_NONE = 1,
    // ScePhyMemPartGame, for USER_MAIN_GAME_RW
    SCE_PHYMEMPART_GAME_RW = 5,
    SCE_PHYMEMPART_PHYCONT = 8,
    SCE_PHYMEMPART_GAME_CDIALOG = 10,
    SCE_PHYMEMPART_GAME = 11,
    SCE_PHYMEMPART_GAME_CDRAM = 12,
};

// Attributes of a memory block type
// The find and info calls show its blocks to an app
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_VISIBLE = 0x00000001;
// Only with the tool DIP switch
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_TOOL_ONLY = 0x00000020;
// CDRAM, in 256 KiB units
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_CDRAM = 0x00000080;
// At given physical pages, of the kernel
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_PADDR_KERNEL = 0x00040000;
// Whole MiB sections
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_SECTION = 0x00080000;
// No checks of a given physical part or a mirror
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_UNCHECKED = 0x01000000;
// Not cleared when allocated
constexpr SceUInt32 MEMBLOCK_TYPE_ATTR_NO_CLEAR = 0x20000000;

struct SceKernelHeapCreateOpt {
    SceSize size;
    SceUInt32 attr;
    SceSize max_size;
    SceUID mem_block;
    SceUInt32 memtype;
    SceUID pid;
    Ptr<void> heap;
};
static_assert(sizeof(SceKernelHeapCreateOpt) == 0x1C);

constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_AUTO_EXTEND = 0x00000001;
constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_MAX_SIZE = 0x00000100;
constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_MEMBLOCK = 0x00000200;
constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_MEMORY_TYPE = 0x00000400;
constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_PID = 0x00000800;
constexpr SceUInt32 SCE_KERNEL_HEAP_ATTR_HAS_HEAP = 0x00001000;

struct SceAllocOpt {
    SceSize size;
    SceUInt32 mmap_kind;
    SceSize align;
    Ptr<void> mmap_base;
    SceSize mmap_size;
};
static_assert(sizeof(SceAllocOpt) == 0x14);

struct SceKernelAllocMemBlockOptKernel {
    SceSize size;
    SceUInt32 unk_4;
    SceUInt32 attr;
    // The address to map the block at
    Ptr<void> vbase;
    // The physical address to use as its base
    SceUInt32 pbase;
    SceSize alignment;
    // The sizes of the extra areas from vbase and after the block
    SceSize extraLow;
    SceSize extraHigh;
    // The block this one is based on
    SceUID baseMemBlock;
    SceUID pid;
    // A SceKernelPAVector
    Ptr<void> pPAV;
    // What the block's size is rounded up to
    SceSize roundupUnitSize;
    SceUInt8 domain;
    // With SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20, the open flags the block allows and the
    // capabilities an opener must have
    SceUInt32 openFlags;
    SceUInt32 capabilities[8];
};
static_assert(sizeof(SceKernelAllocMemBlockOptKernel) == 0x58);

// Attributes of an allocation, most of which enable a member of its option
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE = 0x00000001;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PBASE = 0x00000002;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT = 0x00000004;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW = 0x00000008;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_HIGH = 0x00000010;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20 = 0x00000020;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_CLIENT_INFO = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_0x20;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_BASE = 0x00000040;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PID = 0x00000080;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_BASENAME = 0x00000200;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_PPAV = 0x00001000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ROUNDUP = 0x00002000;
// sceKernelOpenMemBlock may open the block
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ENABLE_OPEN = 0x00004000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_DOMAIN = 0x00010000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_NOPHYPAGE = 0x00020000;
// Don't map the block
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_DONT_MAP = 0x00040000;
// The block is physically contiguous
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT = 0x00200000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_UNK = 0x00400000;
// The block shares its base block's address or physical pages, with HAS_BASE
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_VBASE = 0x00800000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_SHARE_PHYPAGE = 0x01000000;
constexpr SceUInt32 SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_ALLOW_PARTIAL_OP = 0x04000000;

// Attributes of a memory block
// Its pages are mapped for the app
constexpr SceUInt32 MEMBLOCK_ATTR_MAPPED = 0x00000040;
// Its pages are one physically contiguous run
constexpr SceUInt32 MEMBLOCK_ATTR_PHYCONT = 0x00000100;

// The flags of sceKernelOpenMemBlock: the opened block is read only, or has the access of its original
constexpr SceUInt32 MEMBLOCK_OPEN_RO = 0x10;
constexpr SceUInt32 MEMBLOCK_OPEN_RW = 0x30;
constexpr SceUInt32 SCE_KERNEL_MEMBLOCK_OPEN_RO = MEMBLOCK_OPEN_RO;
constexpr SceUInt32 SCE_KERNEL_MEMBLOCK_OPEN_RW = MEMBLOCK_OPEN_RW;

// A row of the memory block type table
struct MemBlockTypeInfo {
    SceKernelMemBlockType type;
    SceUInt32 code;
    SceUInt32 attr;
    // The biggest alignment a block of the type may ask for
    SceSize max_alignment;
};

// Returns the row of type, or null
const MemBlockTypeInfo *find_type_info(SceKernelMemBlockType type);
// Returns whether the find and info calls show blocks of the type to an app
bool is_visible_type(SceKernelMemBlockType type);

// Checks of an app's block, which return 0 or the error. The type check gives the type's row.
SceInt32 check_user_type(SceKernelMemBlockType type, const MemBlockTypeInfo *&info);
SceInt32 check_user_size(const MemBlockTypeInfo &info, SceSize size);
SceInt32 check_user_alignment(const MemBlockTypeInfo &info, SceSize alignment);

// The base address of each user partition
constexpr Address USER_CDRAM_BASE = 0x60000000;
constexpr Address USER_CDIALOG_NC_BASE = 0x68000000;
constexpr Address USER_UNCACHE_BASE = 0x70000000;
constexpr Address USER_IO_BASE = 0x80000000;
constexpr Address USER_MAIN_BASE = 0x81000000;
constexpr Address USER_CDIALOG_BASE = 0xD0000000;
constexpr Address USER_SHARED_BASE = 0xE0000000;
// The main partition runs up to the common dialog one
constexpr SceSize USER_MAIN_SIZE = USER_CDIALOG_BASE - USER_MAIN_BASE;

enum class PhyMemPart {
    Game,
    PhyCont,
    GameCdram,
    GameCDialog,
    // Memory no free size of the app counts
    Other,
    Count,
};

// The bytes of an app's Game part before its title grows it
constexpr SceSize GAME_PART_SIZE = MiB(256);

// The PhyCont and GameCDialog parts an app's blocks take from
constexpr SceSize PHYCONT_PART_SIZE = MiB(26);
constexpr SceSize GAME_CDIALOG_PART_SIZE = MiB(9);

// The GameCdram part, physical 0x20000000 to 0x27000000, which apps see from 0x61000000
constexpr SceSize GAME_CDRAM_PART_SIZE = MiB(112);
constexpr Address GAME_CDRAM_VBASE = 0x61000000;
constexpr SceSize GAME_CDRAM_UNITS = GAME_CDRAM_PART_SIZE / MEMBLOCK_CDRAM_UNIT;

// The memory types the info calls report
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL_NC = 0x80;
constexpr SceUInt32 SCE_KERNEL_MEMORY_TYPE_NORMAL = 0xD0;

// A memory block that guest code refers to by UID
class MemBlock final : public WithClass<MemBlock, DLink> {
public:
    MemBlock(std::string_view name, SceKernelMemBlockType type, PhyMemPart part, Address vbase, SceSize size, SceSize extra_low, SceSize extra_high)
        : WithClass(name)
        , type(type)
        , part(part)
        , vbase(vbase)
        , size(size)
        , extra_low(extra_low)
        , extra_high(extra_high) {}

    // The range between the extra low and the extra high bytes, which has pages
    Address mapped_base() const { return vbase + extra_low; }
    SceSize mapped_size() const { return size - extra_low - extra_high; }
    // Returns what the info calls report.
    SceKernelMemBlockInfo info() const;
    // The bytes its pages take from its part, with its mutex held or before it is listed
    SceSize charged_size() const;
    bool is_openable() const override { return openable; }

    const SceKernelMemBlockType type;
    // The part its pages are charged to
    const PhyMemPart part;
    // The whole range, with the extra bytes
    const Address vbase;
    const SceSize size;
    // The bytes at the start that have no pages, like the guard page below a thread's stack
    const SceSize extra_low;
    // The bytes at the end that have no pages
    const SceSize extra_high;
    // Guards the attributes and the lock refs. The free holds it, so a lock ref is taken before the
    // free or not at all.
    std::mutex mutex;
    SceUInt32 attr = MEMBLOCK_ATTR_MAPPED;
    // The lock refs kernel code holds on it, like the one of a block registered or mapped for the GPU.
    // The app's free of a block with one gives BLOCK_IN_USE, and the block stays.
    SceUInt16 lock_ref = 0;
    // sceKernelOpenMemBlock finds it by its name
    bool openable = false;
    // The open flags an open may ask for, and the capability bits an opener must have
    SceUInt32 open_flags = 0;
    std::array<SceUInt32, 8> capabilities{};
    std::optional<MemBlockClientInfo> client_info;
    std::atomic<SceUInt32> open_clients{ 0 };
    bool counted = true;
};

using MemBlockRef = Ref<MemBlock>;

// A slot for a block for code. A free one has the UID -1 and keeps the size of the block it had.
struct VmBlock {
    SceUID uid = -1;
    SceSize size = 0;
};

// The slots an app has for its blocks for code, and the address space the blocks share
constexpr size_t VM_BLOCK_SLOTS = 32;
constexpr SceSize VM_SPACE_SIZE = MiB(16);

struct SysmemState;

// A lock ref on a memory block, given back when it goes
class [[nodiscard]] MemBlockLock {
public:
    MemBlockLock(MemBlockLock &&) noexcept = default;
    // The lock ref this one had goes with the other
    MemBlockLock &operator=(MemBlockLock &&other) noexcept {
        std::swap(ref, other.ref);
        return *this;
    }
    ~MemBlockLock();

    const MemBlockRef &block() const { return ref; }

private:
    friend std::expected<MemBlockLock, SceInt32> lock_block(KernelState &kernel, SceUID uid);
    friend std::optional<MemBlockLock> lock_block_at(SysmemState &state, Address addr);
    explicit MemBlockLock(MemBlockRef block)
        : ref(std::move(block)) {}

    MemBlockRef ref;
};

struct SysmemState {
    std::mutex mutex;
    // The blocks that own their pages, by base address. An opened block isn't here, it has the address
    // of its original.
    std::map<Address, MemBlockRef> blocks;
    std::vector<std::weak_ptr<SecondarySharedMemBlock>> secondary_shared_blocks;
    std::map<SceUID, KernelHeap> heaps;

    // The bytes the blocks take from each physical part
    std::array<SceSize, static_cast<size_t>(PhyMemPart::Count)> part_used{};
    // The bytes of the app's Game part
    SceSize game_size = GAME_PART_SIZE;
    // The GameCdram units the blocks hold
    std::bitset<GAME_CDRAM_UNITS> game_cdram_units;

    // The blocks for code, each in the first slot that was free
    std::array<VmBlock, VM_BLOCK_SLOTS> vm_blocks;
    // The address space they take. A free with the UID -1 takes a size off it that isn't held, so it
    // can wrap below 0.
    SceSize vm_space_used = 0;
    bool vm_domain_open = false;

    // Returns the block that holds addr, or null.
    MemBlockRef find_containing(Address addr) const {
        const auto it = blocks.upper_bound(addr);
        if (it == blocks.begin())
            return nullptr;
        const MemBlockRef &block = std::prev(it)->second;
        return addr - block->vbase < block->size ? block : nullptr;
    }

    // Returns the block at addr of exactly size bytes, or null.
    MemBlockRef find_exact(Address addr, SceSize size) const {
        const auto it = blocks.find(addr);
        if (it == blocks.end() || it->second->size != size)
            return nullptr;
        return it->second;
    }
};

// Allocates a block of the row's type of size bytes with the options the attr of opt names: at its
// vbase, or else at the lowest address of its partition that fits and is a multiple of its alignment,
// the first extraLow and the last extraHigh of them with no pages, openable with ENABLE_OPEN. The app has no UID for it until
// open_block. Gives the error that stopped it.
std::expected<MemBlockRef, SceInt32> alloc_block(MemState &mem, SysmemState &state, std::string_view name, const MemBlockTypeInfo &info, SceSize size, const SceKernelAllocMemBlockOptKernel &opt);
// Allocates a block like alloc_block that its part never refuses, for a range the caller commits later
std::expected<MemBlockRef, SceInt32> reserve_block(MemState &mem, SysmemState &state, std::string_view name, const MemBlockTypeInfo &info, SceSize size, Address fixed_base);
// Allocates a USER_MAIN_R block of the shell in the shared partition, which takes nothing from the app
MemBlockRef alloc_shared_block(MemState &mem, SysmemState &state, std::string_view name, SceSize size);
// Gives the app a UID for a block. An openable block gets DUPLICATE_NAME and no UID when an openable
// object has its name.
SceInt32 open_block(KernelState &kernel, SysmemState &state, const MemBlockRef &block);
// Opens the openable block with this name, which gives the app the UID of a new block at the address
// of the original, with flags MEMBLOCK_OPEN_RO or MEMBLOCK_OPEN_RW. It has no pages of its own, so it
// takes no memory and its free leaves the original as it is. Gives the error that stopped it.
std::expected<SceUID, SceInt32> open_client_block(KernelState &kernel, MemState &mem, SysmemState &state, std::string_view name, SceUInt32 flags);
// Takes a lock ref on the block the app has this UID for, or gives the find's error
std::expected<MemBlockLock, SceInt32> lock_block(KernelState &kernel, SceUID uid);
// Takes a lock ref on the block that holds addr, also one the app has no UID for. Nothing for an
// address in no block.
std::optional<MemBlockLock> lock_block_at(SysmemState &state, Address addr);
// Whether the app may run the size bytes at addr: each of them is in the mapped part of a block the
// app may read and run but not write
bool is_executable_range(SysmemState &state, Address addr, SceSize size, SecondaryMemblockState *secondary = nullptr);
// Takes the pages of a locked block away from the app. They keep their contents, and the find and the
// info of an address in them give VA2PA_FAULT. Does nothing for a block that isn't mapped.
void unmap_block(KernelState &kernel, MemState &mem, SysmemState &state, const MemBlockLock &lock);
// Gives the app back the pages of a locked block. Does nothing for a block that is mapped, or one
// the app freed.
void map_block(MemState &mem, SysmemState &state, const MemBlockLock &lock);
// Frees a block the app has no UID for and its pages. Does nothing for a block freed already, and a
// lock ref keeps the block.
void free_block(MemState &mem, SysmemState &state, const MemBlockRef &block);
// Frees the block the app has this UID for and its pages. The UID goes even when a lock ref keeps
// the block, which gives BLOCK_IN_USE.
SceInt32 free_block_by_uid(KernelState &kernel, MemState &mem, SysmemState &state, SceUID uid, SceUID thread_id);
// Takes size bytes from a part for kernel memory that has no block here, or gives NO_FREE_PHYSICAL_PAGE
SceInt32 charge_part(SysmemState &state, PhyMemPart part, SceSize size);
// Gives back what charge_part took
void uncharge_part(SysmemState &state, PhyMemPart part, SceSize size);
// Returns the free bytes of a part the free sizes report, with the state's mutex held
SceSize free_size(const SysmemState &state, PhyMemPart part);
// Finds the block with this UID, or gives INVALID_UID, or INVALID_UID_CLASS for another class or a thread
std::expected<MemBlockRef, SceInt32> find_block(KernelState &kernel, SceUID uid);

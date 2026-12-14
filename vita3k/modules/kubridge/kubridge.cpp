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

// HLE overrides for kubridge exports that cannot run as LLE.
// kubridge's mem*/exception functions depend on firmware-specific offsets
// and ARM MMU page table manipulation, which don't work in an emulator.
// These HLE implementations provide equivalent functionality using
// Vita3K's memory system.

#include "../SceSysmem/SceSysmemForDriver.h"

#include <module/module.h>

#include <cpu/state.h>
#include <kernel/memory.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

TRACY_MODULE_NAME(kubridge);

// kubridge protection flags
constexpr uint32_t KU_KERNEL_PROT_NONE = 0x00;
constexpr uint32_t KU_KERNEL_PROT_READ = 0x40;
constexpr uint32_t KU_KERNEL_PROT_WRITE = 0x20;
constexpr uint32_t KU_KERNEL_PROT_EXEC = 0x10;

// kubridge commit opt attr
constexpr uint32_t KU_KERNEL_MEM_COMMIT_ATTR_HAS_BASE = 0x1;

struct KuKernelMemCommitOpt {
    uint32_t size;
    uint32_t attr;
    SceUID baseBlock;
    uint32_t baseOffset;
};

struct KuKernelExceptionHandlerOpt {
    uint32_t size;
};

// The pages kubridge protects, from their start, with the flag their fault callback reads. A later
// protect, commit or decommit of a page clears the flag, so the memory state neither keeps nor applies
// again a permission the app has since replaced.
struct KubridgeRange {
    uint32_t size = 0;
    MemPerm perm = MemPerm::None;
    std::shared_ptr<std::atomic<bool>> live;
};

struct KubridgeState {
    std::mutex mutex;
    std::map<Address, KubridgeRange> ranges;
};

LIBRARY_INIT(SceKubridge) {
    emuenv.kernel.obj_store.create<KubridgeState>();
}

// Page fault callback, called from a signal handler. It notes the abort on this host thread's CPU and
// halts it, so the thread runs the registered abort handler, if any.
static bool abort_aware_fault_callback(Address fault_addr, bool write, Address range_start, uint32_t range_size, MemPerm perm, const std::atomic<bool> &live) {
    // A later call replaced this permission: the protection goes, with no abort
    if (!live.load())
        return true;
    // A protection merged with this one runs it for a fault in the other's pages too, and the Vita
    // protects whole pages, so only a fault in this range's pages is its own
    const Address pages_start = align_down(range_start, STANDARD_PAGE_SIZE);
    const uint64_t pages_end = align(static_cast<uint64_t>(range_start) + range_size, STANDARD_PAGE_SIZE);
    if (fault_addr < pages_start || fault_addr >= pages_end)
        return false;
    // A merge with a no access protection can make a read fault in a read only range, which allows it
    if (perm == MemPerm::ReadOnly && !write)
        return false;
    CPUState *cpu = get_current_cpu_state();
    if (cpu) {
        cpu->abort_fault_addr.store(fault_addr);
        cpu->abort_pending.store(true);
        cpu->request_stop(); // Only sets an atomic, so it is signal safe
    }
    return true;
}

// Protects the pages at va with a kubridge permission, after they lose the one they had
static void protect_range(EmuEnvState &emuenv, KubridgeState &state, Address va, uint32_t len, MemPerm perm) {
    auto live = std::make_shared<std::atomic<bool>>(true);
    add_protect(emuenv.mem, va, len, perm, [va, len, perm, live](Address fault_addr, bool write) {
        return abort_aware_fault_callback(fault_addr, write, va, len, perm, *live);
    });
    state.ranges[va] = { len, perm, std::move(live) };
}

// Gives the pages from va the permission perm, which replaces what kubridge gave them before. A range
// that also covers other pages keeps its permission on those.
static void set_range_perm(EmuEnvState &emuenv, Address va, uint32_t len, MemPerm perm) {
    KubridgeState &state = *emuenv.kernel.obj_store.get<KubridgeState>();
    const std::lock_guard<std::mutex> lock(state.mutex);
    const Address begin = align_down(va, STANDARD_PAGE_SIZE);
    const uint64_t end = align(static_cast<uint64_t>(va) + len, STANDARD_PAGE_SIZE);

    // The ranges sharing a page with these, which start below their end
    std::vector<std::pair<Address, KubridgeRange>> replaced;
    for (auto it = state.ranges.begin(); it != state.ranges.end() && it->first < end;) {
        if (static_cast<uint64_t>(it->first) + it->second.size > begin) {
            it->second.live->store(false);
            replaced.emplace_back(*it);
            it = state.ranges.erase(it);
        } else {
            ++it;
        }
    }

    if (perm == MemPerm::None || perm == MemPerm::ReadOnly)
        protect_range(emuenv, state, begin, static_cast<uint32_t>(end - begin), perm);
    // For ReadWrite the old callback now permits the next access. Leave unrelated renderer protections in place.

    // What the replaced ranges covered outside these pages keeps its permission
    for (const auto &[start, range] : replaced) {
        const uint64_t range_end = static_cast<uint64_t>(start) + range.size;
        if (start < begin)
            protect_range(emuenv, state, start, begin - start, range.perm);
        if (range_end > end)
            protect_range(emuenv, state, static_cast<Address>(end), static_cast<uint32_t>(range_end - end), range.perm);
    }
}

// Convert kubridge protection flags to Vita3K MemPerm.
// Note: EXEC is not mapped — dynarmic handles execute permission separately.
static MemPerm ku_prot_to_memperm(uint32_t prot) {
    if (prot & KU_KERNEL_PROT_WRITE)
        return MemPerm::ReadWrite;
    if (prot & KU_KERNEL_PROT_READ)
        return MemPerm::ReadOnly;
    return MemPerm::None;
}

// kuKernelMemProtect — change memory protection on a range.
// Uses add_protect for restrictive permissions (so fault handler can catch access),
// and remove_protect to restore access.
EXPORT(int, kuKernelMemProtect, Ptr<void> addr, SceSize len, uint32_t prot) {
    TRACY_FUNC(kuKernelMemProtect, addr, len, prot);
    if (!addr || len == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const MemPerm perm = ku_prot_to_memperm(prot);

    // A restrictive permission uses add_protect, so the fault handler catches a violation gracefully:
    // if an exception handler is registered, the fault callback halts the CPU and the thread then runs
    // the ARM handler. ReadWrite or more permissive just unprotects.
    set_range_perm(emuenv, addr.address(), len, perm);

    LOG_DEBUG("kuKernelMemProtect: addr={} len={} prot=0x{:02X} -> perm={}",
        log_hex(addr.address()), len, prot, static_cast<int>(perm));
    return 0;
}

// Makes a block of the type at the address addr holds, or anywhere in its partition for NULL, and
// writes its base to addr
EXPORT(SceUID, kuKernelMemReserve, Ptr<Ptr<void>> addr, SceSize size, SceKernelMemBlockType memBlockType) {
    TRACY_FUNC(kuKernelMemReserve, addr, size, memBlockType);
    if (!addr)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const MemBlockTypeInfo *info = find_type_info(memBlockType);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_MEMBLOCK_TYPE);

    auto &mem = emuenv.mem;
    const auto state = emuenv.kernel.obj_store.get<SysmemState>();
    const auto block = reserve_block(mem, *state, "kubridge_reserve", *info, size, (*addr.get(mem)).address());
    if (!block)
        return RET_ERROR(block.error());
    open_block(emuenv.kernel, *state, *block);
    *addr.get(mem) = Ptr<void>((*block)->vbase);

    LOG_DEBUG("kuKernelMemReserve: addr=0x{:08X} size={} type=0x{:08X} uid=0x{:08X}",
        (*block)->vbase, size, static_cast<uint32_t>(memBlockType), (*block)->uid);
    return (*block)->uid;
}

// kuKernelMemCommit — commit physical pages to a reserved range.
// Memory is already committed at Reserve time. Apply requested protection.
// When baseBlock mirroring is required, this should use add_external_mapping().
EXPORT(int, kuKernelMemCommit, Ptr<void> addr, SceSize len, uint32_t prot, Ptr<KuKernelMemCommitOpt> pOpt) {
    TRACY_FUNC(kuKernelMemCommit, addr, len, prot, pOpt);
    if (!addr || len == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    if (pOpt) {
        auto *opt = pOpt.get(emuenv.mem);
        if (opt->attr & KU_KERNEL_MEM_COMMIT_ATTR_HAS_BASE) {
            LOG_WARN("kuKernelMemCommit: baseBlock mirrors not yet implemented (baseBlock=0x{:08X} offset=0x{:08X})",
                opt->baseBlock, opt->baseOffset);
        }
    }

    const MemPerm perm = ku_prot_to_memperm(prot);
    const Address va = addr.address();

    set_range_perm(emuenv, va, len, perm);

    LOG_DEBUG("kuKernelMemCommit: addr={} len={} prot=0x{:02X} -> perm={}",
        log_hex(va), len, prot, static_cast<int>(perm));
    return 0;
}

// kuKernelMemDecommit — release physical pages from a committed range.
// Uses add_protect so the fault handler catches accesses gracefully
// instead of crashing the emulator.
EXPORT(int, kuKernelMemDecommit, Ptr<void> addr, SceSize len) {
    TRACY_FUNC(kuKernelMemDecommit, addr, len);
    if (!addr || len == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const Address va = addr.address();
    set_range_perm(emuenv, va, len, MemPerm::None);

    LOG_DEBUG("kuKernelMemDecommit: addr={} len={}", log_hex(va), len);
    return 0;
}

// kuKernelRegisterExceptionHandler — register user-mode exception handler.
// On real Vita, kubridge hooks ARM exception vectors (DABT/PABT/UNDEF).
// In Vita3K, we store the handler address and the thread calls it when
// a page fault from the add_protect callback notes an abort.
EXPORT(int, kuKernelRegisterExceptionHandler, uint32_t exceptionType,
    Ptr<void> pHandler, Ptr<Ptr<void>> pOldHandler, Ptr<KuKernelExceptionHandlerOpt> pOpt) {
    TRACY_FUNC(kuKernelRegisterExceptionHandler, exceptionType, pHandler, pOldHandler, pOpt);
    if (exceptionType >= KernelState::EXCEPTION_HANDLER_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    // Only DABT (type 0) is currently dispatched.
    // PABT (1) and UNDEF (2) are stored but never fired.
    if (exceptionType != 0)
        LOG_WARN("kuKernelRegisterExceptionHandler: type={} stored but not yet dispatched (only DABT=0 is)",
            exceptionType);

    const Address old_handler = emuenv.kernel.exception_handlers[exceptionType].exchange(pHandler.address());

    if (pOldHandler) {
        *pOldHandler.get(emuenv.mem) = Ptr<void>(old_handler);
    }

    LOG_INFO("kuKernelRegisterExceptionHandler: type={} handler=0x{:08X} old=0x{:08X}",
        exceptionType, pHandler.address(), old_handler);
    return 0;
}

// kuKernelReleaseExceptionHandler — unregister exception handler.
EXPORT(void, kuKernelReleaseExceptionHandler, uint32_t exceptionType) {
    TRACY_FUNC(kuKernelReleaseExceptionHandler, exceptionType);
    if (exceptionType < KernelState::EXCEPTION_HANDLER_MAX) {
        const Address old = emuenv.kernel.exception_handlers[exceptionType].exchange(0);
        LOG_INFO("kuKernelReleaseExceptionHandler: type={} old=0x{:08X}", exceptionType, old);
    }
}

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

#include "SceLibKernel.h"
#include <modules/module_parent.h>
#include <v3kprintf.h>

#include <../SceAppMgr/SceAppMgr.h>
#include <../SceIofilemgr/SceIofilemgr.h>
#include <../SceKernelModulemgr/SceModulemgr.h>
#include <../SceKernelThreadMgr/SceThreadmgr.h>
#include <../SceKernelThreadMgr/lightweight.h>
#include <../SceSblSsMgr/SceSblAimgr.h>
#include <appmgr/functions.h>

#include <cpu/state.h>
#include <dlmalloc.h>
#include <io/functions.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <packages/functions.h>

#include <io/device.h>
#include <io/io.h>
#include <io/types.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/guest_string.h>
#include <rtc/rtc.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <system_error>
#include <type_traits>
#include <unordered_map>

enum class TimerFlags : uint32_t {
    FIFO_THREAD = 0x00000000,
    PRIORITY_THREAD = 0x00002000,
    MANUAL_RESET = 0x00000000,
    AUTOMATIC_RESET = 0x00000100,
    ALL_NOTIFY = 0x00000000,
    WAKE_ONLY_NOTIFY = 0x00000800,

    OPENABLE = 0x00000080,
};

TRACY_MODULE_NAME(SceLibKernel);

struct SceClibMspaceStats {
    SceSize capacity;
    SceSize footprint;
    SceSize peakInUse;
    SceSize currentInUse;
};
static_assert(sizeof(SceClibMspaceStats) == 0x10);

static int get_clib_mspace_stats(EmuEnvState &emuenv, SceUID thread_id, Ptr<void> space, Ptr<SceClibMspaceStats> output) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    if (!space || !output)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    MemState &mem = caller->cpu->mem;
    SceClibMspaceStats stats{};
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
        const auto it = mem.clib_mspaces.find(space.address());
        mspace handle = space.get(mem);
        if (it == mem.clib_mspaces.end() || !handle)
            return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

        const struct mallinfo info = mspace_mallinfo(handle);
        stats.capacity = it->second.capacity;
        stats.footprint = static_cast<SceSize>(mspace_footprint(handle));
        stats.peakInUse = static_cast<SceSize>(info.usmblks);
        stats.currentInUse = static_cast<SceSize>(info.uordblks);
    } else {
        GuestMspaceStats guest_stats{};
        if (!guest_mspace_stats(mem, space.address(), guest_stats))
            return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
        stats.capacity = guest_stats.capacity;
        stats.footprint = guest_stats.footprint;
        stats.peakInUse = guest_stats.peak_in_use;
        stats.currentInUse = guest_stats.current_in_use;
    }

    if (!write_guest_memory(mem, output.address(), &stats, sizeof(stats)))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    return SCE_KERNEL_OK;
}

VAR_EXPORT(__sce_libcparam) {
    // This variable almost newer used. So I return something that looks good, but not exacly correct.
    const auto param = emuenv.kernel.get_process_param(mem);
    return ExportedVariable{ param ? param.get(mem)->sce_libc_param.address() : 0, {} };
}

VAR_EXPORT(__stack_chk_guard) {
    return make_stack_chk_guard(mem);
}

EXPORT(int, __sce_aeabi_idiv0) {
    TRACY_FUNC(__sce_aeabi_idiv0);
    LOG_ERROR("Division by zero");
    return UNIMPLEMENTED();
}

EXPORT(int, __sce_aeabi_ldiv0) {
    TRACY_FUNC(__sce_aeabi_ldiv0);
    LOG_ERROR("Division by zero");
    return UNIMPLEMENTED();
}

EXPORT(int, __stack_chk_fail) {
    TRACY_FUNC(__stack_chk_fail);
    LOG_CRITICAL("Stack corruption on TID: {}", thread_id);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    auto ctx = thread->cpu->get_context();
    LOG_ERROR("{}", ctx.description());

    assert(false); // if this triggers then something is seriously wrong somewhere else

    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, const char *name, unsigned int attr, int init_count, Ptr<SceKernelLwMutexOptParam> opt_param) {
    TRACY_FUNC(_sceKernelCreateLwMutex, workarea, name, attr, init_count, opt_param);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    Ptr<SceKernelCreateLwMutex_opt> options = Ptr<SceKernelCreateLwMutex_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateLwMutex_opt)));
    options.get(thread->cpu->mem)->init_count = init_count;
    options.get(thread->cpu->mem)->opt_param = opt_param;
    int res = CALL_EXPORT(__sceKernelCreateLwMutex, workarea, name, attr, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateLwMutex_opt));
    return res;
}

EXPORT(int, sceClibAbort) {
    TRACY_FUNC(sceClibAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibDprintf) {
    TRACY_FUNC(sceClibDprintf);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibLookCtypeTable, uint32_t param1) {
    TRACY_FUNC(sceClibLookCtypeTable, param1);
    if (param1 < 128) {
        const uint8_t arr[128] = {
            0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x08, 0x08, 0x08, 0x08, 0x08, 0x20, 0x20,
            0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
            0x18, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
            0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
            0x10, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
            0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x10, 0x10, 0x10, 0x10, 0x10,
            0x10, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
            0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x10, 0x10, 0x10, 0x10, 0x20
        };
        return arr[param1];
    } else {
        return 0;
    }
}

EXPORT(Ptr<void>, sceClibMemchr, Ptr<const void> src, int ch, SceSize len) {
    TRACY_FUNC(sceClibMemchr, src, ch, len);
    if (!len)
        return {};
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibMemchr: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const void *found = std::memchr(src.get(mem), ch, len);
        return Ptr<void>(const_cast<void *>(found), mem);
    }

    std::array<uint8_t, 256> bytes{};
    for (SceSize offset = 0; offset < len;) {
        const uint64_t address = uint64_t(src.address()) + offset;
        const SceSize chunk = std::min<SceSize>(len - offset, bytes.size());
        if (address > std::numeric_limits<Address>::max()
            || !read_guest_memory(mem, static_cast<Address>(address), bytes.data(), chunk)) {
            LOG_ERROR("sceClibMemchr: invalid secondary memory range at {} of size {}", log_hex(src.address()), log_hex(len));
            thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
            return {};
        }
        if (const void *found = std::memchr(bytes.data(), ch, chunk))
            return Ptr<void>(static_cast<Address>(address + (static_cast<const uint8_t *>(found) - bytes.data())));
        offset += chunk;
    }
    return {};
}

EXPORT(int, sceClibMemcmp, Ptr<const void> s1, Ptr<const void> s2, SceSize len) {
    TRACY_FUNC(sceClibMemcmp, s1, s2, len);
    if (!len)
        return 0;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        return std::memcmp(s1.get(mem), s2.get(mem), len);
    int result = 0;
    if (!compare_guest_memory(mem, s1.address(), s2.address(), len, false, result)) {
        LOG_ERROR("sceClibMemcmp: invalid secondary memory range ({:#x}, {:#x}, {})", s1.address(), s2.address(), len);
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return result;
}

EXPORT(int, sceClibMemcmpConstTime) {
    TRACY_FUNC(sceClibMemcmpConstTime);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMemcpy, Ptr<void> dst, Ptr<const void> src, SceSize len) {
    TRACY_FUNC(sceClibMemcpy, dst, src, len);
    if (!len)
        return dst;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibMemcpy: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        std::memcpy(dst.get(mem), src.get(mem), len);
    else if (!copy_guest_memory(mem, dst.address(), src.address(), len)) {
        LOG_ERROR("sceClibMemcpy: invalid or overlapping secondary memory ranges");
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return dst;
}

EXPORT(int, sceClibMemcpyChk) {
    TRACY_FUNC(sceClibMemcpyChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMemcpy_safe, Ptr<void> dst, const Ptr<void> src, SceSize len) {
    TRACY_FUNC(sceClibMemcpy_safe, dst, src, len);
    /*
    should be 1:1 to real hw, asserts are in the same position as decompiled code,
    still call memcpy when the breakpoint happens just like in real hw, should practically
    be the same as just calling memcpy, but with a bit more checks for the developers,
    asserts do get annoying if the game tends to do memcpy on overlapping pointers, which is weird,
    if they in fact do get annoying very easily they can just be deleted, we still have the log_error
    */
    if (len == 0)
        return dst;

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMemcpy_safe: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = caller->cpu->mem;
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        if (!copy_guest_memory(mem, dst.address(), src.address(), len)) {
            LOG_ERROR("sceClibMemcpy_safe: invalid or overlapping secondary memory ranges");
            caller->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
            return {};
        }
        return dst;
    }

    if (dst.address() == src.address()) {
        LOG_ERROR("sceClibMemcpy({},{},{}) src == dst", log_hex_full(src.address()), log_hex_full(dst.address()), len);
        assert(false);
        CALL_EXPORT(sceClibMemcpy, dst, Ptr<const void>(src.address()), len);
        return dst;
    }
    const auto diff = std::abs(static_cast<int>(src.address() - dst.address()));
    if (len > diff) {
        LOG_ERROR("sceClibMemcpy({},{},{}) src/dst overlap", log_hex_full(src.address()), log_hex_full(dst.address()), len);
        assert(false);
    }
    CALL_EXPORT(sceClibMemcpy, dst, Ptr<const void>(src.address()), len);
    return dst;
}

EXPORT(Ptr<void>, sceClibMemmove, Ptr<void> dst, Ptr<const void> src, SceSize len) {
    TRACY_FUNC(sceClibMemmove, dst, src, len);
    if (!len)
        return dst;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibMemmove: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        std::memmove(dst.get(mem), src.get(mem), len);
    else if (!move_guest_memory(mem, dst.address(), src.address(), len)) {
        LOG_ERROR("sceClibMemmove: invalid secondary memory ranges");
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return dst;
}

EXPORT(int, sceClibMemmoveChk) {
    TRACY_FUNC(sceClibMemmoveChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMemset, Ptr<void> dst, int ch, SceSize len) {
    TRACY_FUNC(sceClibMemset, dst, ch, len);
    if (!len)
        return dst;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibMemset: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        std::memset(dst.get(mem), ch, len);
        return dst;
    }
    if (!fill_guest_memory(mem, dst.address(), static_cast<uint8_t>(ch), len)) {
        LOG_ERROR("sceClibMemset: invalid secondary memory range at {} of size {}", log_hex(dst.address()), log_hex(len));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return dst;
}

EXPORT(int, sceClibMemsetChk) {
    TRACY_FUNC(sceClibMemsetChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMspaceCalloc, Ptr<void> space, uint32_t elements, uint32_t size) {
    TRACY_FUNC(sceClibMspaceCalloc, space, elements, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceCalloc: invalid calling thread {}", thread_id);
        return {};
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::calloc, space.address(), 0, elements, size, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceCalloc: invalid secondary heap {:#x}", space.address());
        return Ptr<void>(result);
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    void *address = mspace_calloc(space.get(emuenv.mem), elements, size);
    return Ptr<void>(address, emuenv.mem);
}

EXPORT(Ptr<void>, sceClibMspaceCreate, Ptr<void> base, uint32_t capacity) {
    TRACY_FUNC(sceClibMspaceCreate, base, capacity);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceCreate: invalid calling thread {}", thread_id);
        return {};
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::create, 0, base.address(), capacity, 0, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceCreate: invalid secondary heap range {:#x} size {:#x}", base.address(), capacity);
        return Ptr<void>(result);
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    mspace space = create_mspace_with_base(base.get(emuenv.mem), capacity, 0);
    if (space)
        emuenv.mem.clib_mspaces.emplace(Ptr<void>(space, emuenv.mem).address(), ClibMspace{ capacity });
    return Ptr<void>(space, emuenv.mem);
}

EXPORT(uint32_t, sceClibMspaceDestroy, Ptr<void> space) {
    TRACY_FUNC(sceClibMspaceDestroy, space);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceDestroy: invalid calling thread {}", thread_id);
        return 0;
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::destroy, space.address(), 0, 0, 0, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceDestroy: invalid secondary heap {:#x}", space.address());
        return result;
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    const uint32_t result = static_cast<uint32_t>(destroy_mspace(space.get(emuenv.mem)));
    emuenv.mem.clib_mspaces.erase(space.address());
    return result;
}

EXPORT(void, sceClibMspaceFree, Ptr<void> space, Ptr<void> address) {
    TRACY_FUNC(sceClibMspaceFree, space, address);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceFree: invalid calling thread {}", thread_id);
        return;
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        guest_mspace_op(caller->cpu->mem, GuestMspaceOp::free, space.address(), address.address(), 0, 0, result);
        return;
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    mspace_free(space.get(emuenv.mem), address.get(emuenv.mem));
}

EXPORT(int, sceClibMspaceIsHeapEmpty) {
    TRACY_FUNC(sceClibMspaceIsHeapEmpty);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMspaceMalloc, Ptr<void> space, uint32_t size) {
    TRACY_FUNC(sceClibMspaceMalloc, space, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceMalloc: invalid calling thread {}", thread_id);
        return {};
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::malloc, space.address(), 0, size, 0, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceMalloc: invalid secondary heap {:#x}", space.address());
        return Ptr<void>(result);
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    void *address = mspace_malloc(space.get(emuenv.mem), size);
    return Ptr<void>(address, emuenv.mem);
}

EXPORT(int, sceClibMspaceMallocStats, Ptr<void> space, Ptr<SceClibMspaceStats> stats) {
    TRACY_FUNC(sceClibMspaceMallocStats, space, stats);
    return get_clib_mspace_stats(emuenv, thread_id, space, stats);
}

EXPORT(int, sceClibMspaceMallocStatsFast) {
    TRACY_FUNC(sceClibMspaceMallocStatsFast);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibMspaceMallocUsableSize) {
    TRACY_FUNC(sceClibMspaceMallocUsableSize);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMspaceMemalign, Ptr<void> space, uint32_t alignment, uint32_t size) {
    TRACY_FUNC(sceClibMspaceMemalign, space, alignment, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceMemalign: invalid calling thread {}", thread_id);
        return {};
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::memalign, space.address(), 0, size, alignment, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceMemalign: invalid secondary heap {:#x}", space.address());
        return Ptr<void>(result);
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    void *address = mspace_memalign(space.get(emuenv.mem), alignment, size);
    return Ptr<void>(address, emuenv.mem);
}

EXPORT(Ptr<void>, sceClibMspaceRealloc, Ptr<void> space, Ptr<void> address, uint32_t size) {
    TRACY_FUNC(sceClibMspaceRealloc, space, address, size);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibMspaceRealloc: invalid calling thread {}", thread_id);
        return {};
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        Address result;
        const auto status = guest_mspace_op(caller->cpu->mem, GuestMspaceOp::realloc, space.address(), address.address(), size, 0, result);
        if (status == GuestMspaceStatus::invalid)
            LOG_ERROR("sceClibMspaceRealloc: invalid secondary heap {:#x} or allocation {:#x}", space.address(), address.address());
        return Ptr<void>(result);
    }
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    void *new_address = mspace_realloc(space.get(emuenv.mem), address.get(emuenv.mem), size);
    return Ptr<void>(new_address, emuenv.mem);
}

EXPORT(int, sceClibMspaceReallocalign) {
    TRACY_FUNC(sceClibMspaceReallocalign);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibPrintf, Ptr<const char> fmt, module::vargs args) {
    TRACY_FUNC(sceClibPrintf, fmt);
    std::vector<char> buffer(KiB(1));

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    const int result = utils::snprintf(buffer.data(), buffer.size(), fmt.get(mem), *thread->cpu, mem, args);

    if (result <= 0) {
        LOG_ERROR("Printf produced no output or formatting failed at {}", log_hex(fmt.address()));
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO("{}", buffer.data());

    return SCE_KERNEL_OK;
}

EXPORT(int, sceClibSnprintf, char *dst, SceSize dst_max_size, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibSnprintf, dst, dst_max_size, fmt);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);

    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    const int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), thread->cpu->mem, args);

    // An empty result is no error, the Vita returns its length of 0
    if (result < 0) {
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }

    return result;
}

EXPORT(int, sceClibSnprintfChk) {
    TRACY_FUNC(sceClibSnprintfChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibStrcatChk) {
    TRACY_FUNC(sceClibStrcatChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<char>, sceClibStrchr, Ptr<const char> str, int c) {
    TRACY_FUNC(sceClibStrchr, str, c);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibStrchr: unknown thread {}", thread_id);
        return {};
    }
    Address result = 0;
    if (module::find_guest_char(thread->cpu->mem, str.address(), c, false, result) != module::GuestStringError::none) {
        LOG_ERROR("sceClibStrchr: invalid guest string at {:#x}", str.address());
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return Ptr<char>(result);
}

EXPORT(int, sceClibStrcmp, Ptr<const char> s1, Ptr<const char> s2) {
    TRACY_FUNC(sceClibStrcmp, s1, s2);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        return std::strcmp(s1.get(mem), s2.get(mem));
    int result = 0;
    if (!compare_guest_memory(mem, s1.address(), s2.address(), UINT32_MAX, true, result)) {
        LOG_ERROR("sceClibStrcmp: invalid secondary strings at {:#x} or {:#x}", s1.address(), s2.address());
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return result;
}

EXPORT(int, sceClibStrcpyChk) {
    TRACY_FUNC(sceClibStrcpyChk);
    return UNIMPLEMENTED();
}

EXPORT(SceSize, sceClibStrlcat, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrlcat, dst, src, len);
    const size_t src_length = std::strlen(src);
    size_t dst_length = 0;
    while (dst_length < len && dst[dst_length] != '\0')
        ++dst_length;
    if (dst_length < len) {
        const size_t copy_length = std::min(src_length, len - dst_length - 1);
        std::memcpy(dst + dst_length, src, copy_length);
        dst[dst_length + copy_length] = '\0';
    }
    return static_cast<SceSize>(dst_length + src_length);
}

EXPORT(int, sceClibStrlcatChk) {
    TRACY_FUNC(sceClibStrlcatChk);
    return UNIMPLEMENTED();
}

EXPORT(SceSize, sceClibStrlcpy, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrlcpy, dst, src, len);
    const size_t src_length = std::strlen(src);
    if (len != 0) {
        const size_t copy_length = std::min(src_length, static_cast<size_t>(len - 1));
        std::memcpy(dst, src, copy_length);
        dst[copy_length] = '\0';
    }
    return static_cast<SceSize>(src_length);
}

EXPORT(int, sceClibStrlcpyChk) {
    TRACY_FUNC(sceClibStrlcpyChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibStrncasecmp, Ptr<const char> s1, Ptr<const char> s2, SceSize len) {
    TRACY_FUNC(sceClibStrncasecmp, s1, s2, len);
    if (!len)
        return 0;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    int result = 0;
    if (module::compare_guest_case_insensitive(thread->cpu->mem, s1.address(), s2.address(), len, result) != module::GuestStringError::none) {
        LOG_ERROR("sceClibStrncasecmp: invalid guest strings at {:#x} or {:#x}", s1.address(), s2.address());
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return result;
}

EXPORT(Ptr<char>, sceClibStrncat, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrncat, dst, src, len);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibStrncat: unknown thread {}", thread_id);
        return {};
    }
    char *res = strncat(dst, src, len);
    return Ptr<char>(res, caller->cpu->mem);
}

EXPORT(int, sceClibStrncatChk) {
    TRACY_FUNC(sceClibStrncatChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibStrncmp, Ptr<const char> s1, Ptr<const char> s2, SceSize len) {
    TRACY_FUNC(sceClibStrncmp, s1, s2, len);
    if (!len)
        return 0;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        return std::strncmp(s1.get(mem), s2.get(mem), len);
    int result = 0;
    if (!compare_guest_memory(mem, s1.address(), s2.address(), len, true, result)) {
        LOG_ERROR("sceClibStrncmp: invalid secondary string ({:#x}, {:#x}, {})", s1.address(), s2.address(), len);
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return result;
}

EXPORT(Ptr<char>, sceClibStrncpy, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrncpy, dst, src, len);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("sceClibStrncpy: unknown thread {}", thread_id);
        return {};
    }
    char *res = strncpy(dst, src, len);
    return Ptr<char>(res, caller->cpu->mem);
}

EXPORT(int, sceClibStrncpyChk) {
    TRACY_FUNC(sceClibStrncpyChk);
    return UNIMPLEMENTED();
}

EXPORT(uint32_t, sceClibStrnlen, Ptr<const char> s1, SceSize maxlen) {
    TRACY_FUNC(sceClibStrnlen, s1, maxlen);
    if (!maxlen)
        return 0;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibStrnlen: unknown thread {}", thread_id);
        return 0;
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        return static_cast<uint32_t>(strnlen(s1.get(mem), maxlen));
    uint32_t length = 0;
    if (module::bounded_guest_string_length(mem, s1.address(), maxlen, length) != module::GuestStringError::none) {
        LOG_ERROR("sceClibStrnlen: invalid secondary string at {:#x}", s1.address());
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return length;
}

EXPORT(Ptr<char>, sceClibStrrchr, Ptr<const char> src, int ch) {
    TRACY_FUNC(sceClibStrrchr, src, ch);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibStrrchr: unknown thread {}", thread_id);
        return {};
    }
    Address result = 0;
    if (module::find_guest_char(thread->cpu->mem, src.address(), ch, true, result) != module::GuestStringError::none) {
        LOG_ERROR("sceClibStrrchr: invalid guest string at {:#x}", src.address());
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return Ptr<char>(result);
}

EXPORT(Ptr<char>, sceClibStrstr, Ptr<const char> s1, Ptr<const char> s2) {
    TRACY_FUNC(sceClibStrstr, s1, s2);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceClibStrstr: unknown thread {}", thread_id);
        return {};
    }
    Address result = 0;
    const auto error = module::find_guest_substring(thread->cpu->mem, s1.address(), s2.address(), result);
    if (error != module::GuestStringError::none) {
        LOG_ERROR("sceClibStrstr: unable to read guest strings at {:#x} and {:#x}", s1.address(), s2.address());
        thread->exit(static_cast<SceInt32>(error == module::GuestStringError::no_memory ? SCE_KERNEL_ERROR_NO_MEMORY : SCE_KERNEL_ERROR_ILLEGAL_ADDR));
    }
    return Ptr<char>(result);
}

EXPORT(int64_t, sceClibStrtoll, const char *str, char **endptr, int base) {
    TRACY_FUNC(sceClibStrtoll, str, endptr, base);
    return strtoll(str, endptr, base);
}

EXPORT(int, sceClibTolower, char ch) {
    TRACY_FUNC(sceClibTolower, ch);
    return tolower(ch);
}

EXPORT(int, sceClibToupper, char ch) {
    TRACY_FUNC(sceClibToupper, ch);
    return toupper(ch);
}

EXPORT(int, sceClibVdprintf) {
    TRACY_FUNC(sceClibVdprintf);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibVprintf, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibVprintf, fmt);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    constexpr int dst_max_size = 1024;
    char dst[dst_max_size];
    int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), thread->cpu->mem, args);
    if (!result) {
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }
    if (result == dst_max_size) {
        LOG_WARN("Predefined buffer too small. Result truncated");
    }
    LOG_INFO("{}", dst);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceClibVsnprintf, char *dst, SceSize dst_max_size, const char *fmt, Address list) {
    TRACY_FUNC(sceClibVsnprintf, dst, dst_max_size, fmt, list);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);

    module::vargs args(list);
    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), thread->cpu->mem, args);

    if (!result) {
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, sceClibVsnprintfChk) {
    TRACY_FUNC(sceClibVsnprintfChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstat) {
    TRACY_FUNC(sceIoChstat);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstatAsync) {
    TRACY_FUNC(sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstatByFd) {
    TRACY_FUNC(sceIoChstatByFd);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoClose2) {
    TRACY_FUNC(sceIoClose2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoCompleteMultiple) {
    TRACY_FUNC(sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDevctl, const char *dev, SceInt cmd, const void *indata, SceSize inlen, void *outdata, SceSize outlen) {
    TRACY_FUNC(sceIoDevctl, dev, cmd, indata, inlen, outdata, outlen);
    if (!dev || !outdata)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    // TODO: Turn the commands into an enum of commands
    switch (cmd) {
    case 12289: { // Get device capacity info?
        assert(outlen == sizeof(SceIoDevInfo));

        auto device = device::get_device(dev);
        if (device == VitaIoDevice::_INVALID) {
            LOG_ERROR("Cannot find device for path: {}", dev);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }

        fs::path dev_path = boost::describe::enum_to_string(device, "");
        fs::path path = emuenv.vita_fs_path / dev_path;
        fs::space_info space = fs::space(path);

        ((SceIoDevInfo *)outdata)->max_size = space.capacity;
        ((SceIoDevInfo *)outdata)->free_size = space.available;
        STUBBED("cluster size = 4096");
        ((SceIoDevInfo *)outdata)->cluster_size = 4096;
        break;
    }
    default: {
        LOG_WARN("Unhandled case for sceIoDevctl cmd={}", cmd);
        assert(false);
        return 0;
    }
    }

    return 0;
}

EXPORT(int, sceIoDevctlAsync) {
    TRACY_FUNC(sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDopen, Ptr<const char> dir) {
    TRACY_FUNC(sceIoDopen, dir);
    return CALL_EXPORT(_sceIoDopen, dir);
}

EXPORT(int, sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(sceIoDread, fd, dir);
    return CALL_EXPORT(_sceIoDread, fd, dir);
}

EXPORT(int, sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat) {
    TRACY_FUNC(sceIoGetstat, file, stat);
    return CALL_EXPORT(_sceIoGetstat, file, stat);
}

EXPORT(int, sceIoGetstatAsync) {
    TRACY_FUNC(sceIoGetstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat) {
    TRACY_FUNC(sceIoGetstatByFd, fd, stat);
    return CALL_EXPORT(_sceIoGetstatByFd, fd, stat);
}

EXPORT(int, sceIoIoctl, SceUID fd, int cmd, Ptr<const void> argp, SceSize arglen, Ptr<void> bufp, SceSize buflen) {
    TRACY_FUNC(sceIoIoctl, fd, cmd, argp, arglen, bufp, buflen);
    constexpr uint32_t io_ioctl_buffctl_set = 0x1001;
    constexpr size_t buffctl_argument_size = 0x20;
    if (static_cast<uint32_t>(cmd) != io_ioctl_buffctl_set) {
        LOG_WARN("Unhandled sceIoIoctl fd={} cmd=0x{:08X} arglen={} buflen={}", fd, static_cast<uint32_t>(cmd), arglen, buflen);
        return UNIMPLEMENTED();
    }
    if (!argp || arglen != buffctl_argument_size)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    LOG_DEBUG("Ignoring sceIoIoctl file-buffer cache hint for fd {}", fd);
    return 0;
}

EXPORT(int, sceIoIoctlAsync) {
    TRACY_FUNC(sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceOff, sceIoLseek, const SceUID fd, const SceOff offset, const SceIoSeekMode whence) {
    TRACY_FUNC(sceIoLseek, fd, offset, whence);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return seek_file(fd, offset, whence, *context->io, export_name);
}

EXPORT(int, sceIoLseekAsync) {
    TRACY_FUNC(sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoMkdir, Ptr<const char> dir, const SceMode mode) {
    TRACY_FUNC(sceIoMkdir, dir, mode);
    return CALL_EXPORT(_sceIoMkdir, dir, mode);
}

EXPORT(int, sceIoMkdirAsync) {
    TRACY_FUNC(sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode) {
    TRACY_FUNC(sceIoOpen, file, flags, mode);
    if (!file) {
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (emuenv.cfg.current_config.file_loading_delay > 0) {
        ThreadHostWait host_wait(context->thread);
        std::this_thread::sleep_for(std::chrono::milliseconds(emuenv.cfg.current_config.file_loading_delay));
    }
    return open_file_guest(*context->io, context->thread->cpu->mem, file, flags, emuenv.vita_fs_path, export_name);
}

EXPORT(SceUID, sceIoOpenAsync, Ptr<const char> file, const int flags, const SceMode mode, Ptr<uint8_t> result) {
    TRACY_FUNC(sceIoOpenAsync, file, flags, mode, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return open_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, file, flags, result, emuenv.vita_fs_path, export_name);
}

EXPORT(SceSSize, sceIoPread, SceUID fd, Ptr<uint8_t> buf, SceSize nbyte, SceOff offset) {
    TRACY_FUNC(sceIoPread, fd, buf, nbyte, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return pread_file_guest(*context->io, context->thread->cpu->mem, fd, buf, nbyte, offset, export_name);
}

EXPORT(int, sceIoPreadAsync) {
    TRACY_FUNC(sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, sceIoPwrite, SceUID fd, Ptr<const uint8_t> buf, SceSize nbyte, SceOff offset) {
    TRACY_FUNC(sceIoPwrite, fd, buf, nbyte, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return pwrite_file_guest(*context->io, context->thread->cpu->mem, fd, buf, nbyte, offset, export_name);
}

EXPORT(int, sceIoPwriteAsync) {
    TRACY_FUNC(sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRead2) {
    TRACY_FUNC(sceIoRead2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRemove, Ptr<const char> path) {
    TRACY_FUNC(sceIoRemove, path);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return remove_file_guest(*context->io, context->thread->cpu->mem, path, emuenv.vita_fs_path, export_name);
}

EXPORT(int, sceIoRemoveAsync) {
    TRACY_FUNC(sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRename, Ptr<const char> oldname, Ptr<const char> newname) {
    TRACY_FUNC(sceIoRename, oldname, newname);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return rename_guest(*context->io, context->thread->cpu->mem, oldname, newname, emuenv.vita_fs_path, export_name);
}

EXPORT(int, sceIoRenameAsync) {
    TRACY_FUNC(sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRmdir, Ptr<const char> path) {
    TRACY_FUNC(sceIoRmdir, path);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return remove_dir_guest(*context->io, context->thread->cpu->mem, path, emuenv.vita_fs_path, export_name);
}

EXPORT(int, sceIoRmdirAsync) {
    TRACY_FUNC(sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSync, Ptr<const char> device, int flag) {
    TRACY_FUNC(sceIoSync, device, flag);
    return CALL_EXPORT(_sceIoSync, device, flag);
}

EXPORT(int, sceIoSyncAsync) {
    TRACY_FUNC(sceIoSyncAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoWrite2) {
    TRACY_FUNC(sceIoWrite2);
    return UNIMPLEMENTED();
}

// The sum of two values, wrapping at the width of their type
template <typename T>
static T wrap_add(T a, T b) {
    using U = std::make_unsigned_t<T>;
    return static_cast<T>(static_cast<U>(a) + static_cast<U>(b));
}

// The difference of two values, wrapping at the width of their type
template <typename T>
static T wrap_sub(T a, T b) {
    using U = std::make_unsigned_t<T>;
    return static_cast<T>(static_cast<U>(a) - static_cast<U>(b));
}

// Sets *store to new_value if it holds value, and returns the old value either way
template <typename T>
static T atomic_compare_and_set(T *store, T value, T new_value) {
    std::atomic_ref(*store).compare_exchange_strong(value, new_value);
    return value;
}

// Adds value to *store, or stores limit instead once the sum reaches it, and returns whether it
// did. Despite the name, that's what a Vita does. The sum is taken at 32 bits for the narrower
// types, so it only wraps at 32 and 64 bits.
template <typename T>
static SceBool atomic_add_unless(T *store, T value, T limit) {
    using Sum = std::conditional_t<sizeof(T) == 8, SceInt64, SceInt32>;
    std::atomic_ref ref(*store);
    T old = ref.load();
    Sum sum;
    do {
        sum = wrap_add<Sum>(old, value);
    } while (!ref.compare_exchange_weak(old, sum >= limit ? limit : static_cast<T>(sum)));
    return sum >= limit;
}

// Decrements *store if it's positive, or at 8 and 16 bits also if it's 0, and returns the old value
template <typename T>
static T atomic_dec_if_positive(T *store) {
    std::atomic_ref ref(*store);
    T old = ref.load();
    while ((sizeof(T) <= 2 ? old >= 0 : old > 0) && !ref.compare_exchange_weak(old, static_cast<T>(old - 1))) {
    }
    return old;
}

EXPORT(SceInt16, sceKernelAtomicAddAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicAddAndGet16, store, value);
    return wrap_add(std::atomic_ref(*store).fetch_add(value), value);
}

EXPORT(SceInt32, sceKernelAtomicAddAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicAddAndGet32, store, value);
    return wrap_add(std::atomic_ref(*store).fetch_add(value), value);
}

EXPORT(SceInt64, sceKernelAtomicAddAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicAddAndGet64, store, value);
    return wrap_add(std::atomic_ref(*store).fetch_add(value), value);
}

EXPORT(SceInt8, sceKernelAtomicAddAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicAddAndGet8, store, value);
    return wrap_add(std::atomic_ref(*store).fetch_add(value), value);
}

EXPORT(SceBool, sceKernelAtomicAddUnless16, SceInt16 *store, SceInt16 value, SceInt16 limit) {
    TRACY_FUNC(sceKernelAtomicAddUnless16, store, value, limit);
    return atomic_add_unless(store, value, limit);
}

EXPORT(SceBool, sceKernelAtomicAddUnless32, SceInt32 *store, SceInt32 value, SceInt32 limit) {
    TRACY_FUNC(sceKernelAtomicAddUnless32, store, value, limit);
    return atomic_add_unless(store, value, limit);
}

EXPORT(SceBool, sceKernelAtomicAddUnless64, SceInt64 *store, SceInt64 value, SceInt64 limit) {
    TRACY_FUNC(sceKernelAtomicAddUnless64, store, value, limit);
    return atomic_add_unless(store, value, limit);
}

EXPORT(SceBool, sceKernelAtomicAddUnless8, SceInt8 *store, SceInt8 value, SceInt8 limit) {
    TRACY_FUNC(sceKernelAtomicAddUnless8, store, value, limit);
    return atomic_add_unless(store, value, limit);
}

EXPORT(SceInt16, sceKernelAtomicAndAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicAndAndGet16, store, value);
    return static_cast<SceInt16>(std::atomic_ref(*store).fetch_and(value) & value);
}

EXPORT(SceInt32, sceKernelAtomicAndAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicAndAndGet32, store, value);
    return static_cast<SceInt32>(std::atomic_ref(*store).fetch_and(value) & value);
}

EXPORT(SceInt64, sceKernelAtomicAndAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicAndAndGet64, store, value);
    return static_cast<SceInt64>(std::atomic_ref(*store).fetch_and(value) & value);
}

EXPORT(SceInt8, sceKernelAtomicAndAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicAndAndGet8, store, value);
    return static_cast<SceInt8>(std::atomic_ref(*store).fetch_and(value) & value);
}

EXPORT(SceInt16, sceKernelAtomicClearAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicClearAndGet16, store, value);
    return static_cast<SceInt16>(std::atomic_ref(*store).fetch_and(static_cast<SceInt16>(~value)) & ~value);
}

EXPORT(SceInt32, sceKernelAtomicClearAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicClearAndGet32, store, value);
    return static_cast<SceInt32>(std::atomic_ref(*store).fetch_and(static_cast<SceInt32>(~value)) & ~value);
}

EXPORT(SceInt64, sceKernelAtomicClearAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicClearAndGet64, store, value);
    return static_cast<SceInt64>(std::atomic_ref(*store).fetch_and(static_cast<SceInt64>(~value)) & ~value);
}

EXPORT(SceInt8, sceKernelAtomicClearAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicClearAndGet8, store, value);
    return static_cast<SceInt8>(std::atomic_ref(*store).fetch_and(static_cast<SceInt8>(~value)) & ~value);
}

EXPORT(void, sceKernelAtomicClearMask16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicClearMask16, store, value);
    std::atomic_ref(*store).fetch_and(static_cast<SceInt16>(~value));
}

EXPORT(void, sceKernelAtomicClearMask32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicClearMask32, store, value);
    std::atomic_ref(*store).fetch_and(static_cast<SceInt32>(~value));
}

EXPORT(void, sceKernelAtomicClearMask64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicClearMask64, store, value);
    std::atomic_ref(*store).fetch_and(static_cast<SceInt64>(~value));
}

EXPORT(void, sceKernelAtomicClearMask8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicClearMask8, store, value);
    std::atomic_ref(*store).fetch_and(static_cast<SceInt8>(~value));
}

EXPORT(SceInt16, sceKernelAtomicCompareAndSet16, SceInt16 *store, SceInt16 value, SceInt16 new_value) {
    TRACY_FUNC(sceKernelAtomicCompareAndSet16, store, value, new_value);
    return atomic_compare_and_set(store, value, new_value);
}

EXPORT(SceInt32, sceKernelAtomicCompareAndSet32, SceInt32 *store, SceInt32 value, SceInt32 new_value) {
    TRACY_FUNC(sceKernelAtomicCompareAndSet32, store, value, new_value);
    return atomic_compare_and_set(store, value, new_value);
}

EXPORT(SceInt64, sceKernelAtomicCompareAndSet64, SceInt64 *store, SceInt64 value, SceInt64 new_value) {
    TRACY_FUNC(sceKernelAtomicCompareAndSet64, store, value, new_value);
    return atomic_compare_and_set(store, value, new_value);
}

EXPORT(SceInt8, sceKernelAtomicCompareAndSet8, SceInt8 *store, SceInt8 value, SceInt8 new_value) {
    TRACY_FUNC(sceKernelAtomicCompareAndSet8, store, value, new_value);
    return atomic_compare_and_set(store, value, new_value);
}

EXPORT(SceInt16, sceKernelAtomicDecIfPositive16, SceInt16 *store) {
    TRACY_FUNC(sceKernelAtomicDecIfPositive16, store);
    return atomic_dec_if_positive(store);
}

EXPORT(SceInt32, sceKernelAtomicDecIfPositive32, SceInt32 *store) {
    TRACY_FUNC(sceKernelAtomicDecIfPositive32, store);
    return atomic_dec_if_positive(store);
}

EXPORT(SceInt64, sceKernelAtomicDecIfPositive64, SceInt64 *store) {
    TRACY_FUNC(sceKernelAtomicDecIfPositive64, store);
    return atomic_dec_if_positive(store);
}

EXPORT(SceInt8, sceKernelAtomicDecIfPositive8, SceInt8 *store) {
    TRACY_FUNC(sceKernelAtomicDecIfPositive8, store);
    return atomic_dec_if_positive(store);
}

EXPORT(SceInt16, sceKernelAtomicGetAndAdd16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAdd16, store, value);
    return std::atomic_ref(*store).fetch_add(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndAdd32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAdd32, store, value);
    return std::atomic_ref(*store).fetch_add(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndAdd64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAdd64, store, value);
    return std::atomic_ref(*store).fetch_add(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndAdd8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAdd8, store, value);
    return std::atomic_ref(*store).fetch_add(value);
}

EXPORT(SceInt16, sceKernelAtomicGetAndAnd16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAnd16, store, value);
    return std::atomic_ref(*store).fetch_and(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndAnd32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAnd32, store, value);
    return std::atomic_ref(*store).fetch_and(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndAnd64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAnd64, store, value);
    return std::atomic_ref(*store).fetch_and(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndAnd8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndAnd8, store, value);
    return std::atomic_ref(*store).fetch_and(value);
}

EXPORT(SceInt16, sceKernelAtomicGetAndClear16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndClear16, store, value);
    return std::atomic_ref(*store).fetch_and(static_cast<SceInt16>(~value));
}

EXPORT(SceInt32, sceKernelAtomicGetAndClear32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndClear32, store, value);
    return std::atomic_ref(*store).fetch_and(static_cast<SceInt32>(~value));
}

EXPORT(SceInt64, sceKernelAtomicGetAndClear64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndClear64, store, value);
    return std::atomic_ref(*store).fetch_and(static_cast<SceInt64>(~value));
}

EXPORT(SceInt8, sceKernelAtomicGetAndClear8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndClear8, store, value);
    return std::atomic_ref(*store).fetch_and(static_cast<SceInt8>(~value));
}

EXPORT(SceInt16, sceKernelAtomicGetAndOr16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndOr16, store, value);
    return std::atomic_ref(*store).fetch_or(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndOr32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndOr32, store, value);
    return std::atomic_ref(*store).fetch_or(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndOr64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndOr64, store, value);
    return std::atomic_ref(*store).fetch_or(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndOr8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndOr8, store, value);
    return std::atomic_ref(*store).fetch_or(value);
}

EXPORT(SceInt16, sceKernelAtomicGetAndSet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSet16, store, value);
    return std::atomic_ref(*store).exchange(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndSet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSet32, store, value);
    return std::atomic_ref(*store).exchange(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndSet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSet64, store, value);
    return std::atomic_ref(*store).exchange(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndSet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSet8, store, value);
    return std::atomic_ref(*store).exchange(value);
}

EXPORT(SceInt16, sceKernelAtomicGetAndSub16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSub16, store, value);
    return std::atomic_ref(*store).fetch_sub(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndSub32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSub32, store, value);
    return std::atomic_ref(*store).fetch_sub(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndSub64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSub64, store, value);
    return std::atomic_ref(*store).fetch_sub(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndSub8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndSub8, store, value);
    return std::atomic_ref(*store).fetch_sub(value);
}

EXPORT(SceInt16, sceKernelAtomicGetAndXor16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicGetAndXor16, store, value);
    return std::atomic_ref(*store).fetch_xor(value);
}

EXPORT(SceInt32, sceKernelAtomicGetAndXor32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicGetAndXor32, store, value);
    return std::atomic_ref(*store).fetch_xor(value);
}

EXPORT(SceInt64, sceKernelAtomicGetAndXor64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicGetAndXor64, store, value);
    return std::atomic_ref(*store).fetch_xor(value);
}

EXPORT(SceInt8, sceKernelAtomicGetAndXor8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicGetAndXor8, store, value);
    return std::atomic_ref(*store).fetch_xor(value);
}

EXPORT(SceInt16, sceKernelAtomicOrAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicOrAndGet16, store, value);
    return static_cast<SceInt16>(std::atomic_ref(*store).fetch_or(value) | value);
}

EXPORT(SceInt32, sceKernelAtomicOrAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicOrAndGet32, store, value);
    return static_cast<SceInt32>(std::atomic_ref(*store).fetch_or(value) | value);
}

EXPORT(SceInt64, sceKernelAtomicOrAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicOrAndGet64, store, value);
    return static_cast<SceInt64>(std::atomic_ref(*store).fetch_or(value) | value);
}

EXPORT(SceInt8, sceKernelAtomicOrAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicOrAndGet8, store, value);
    return static_cast<SceInt8>(std::atomic_ref(*store).fetch_or(value) | value);
}

EXPORT(void, sceKernelAtomicSet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicSet16, store, value);
    std::atomic_ref(*store).store(value);
}

EXPORT(void, sceKernelAtomicSet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicSet32, store, value);
    std::atomic_ref(*store).store(value);
}

EXPORT(void, sceKernelAtomicSet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicSet64, store, value);
    std::atomic_ref(*store).store(value);
}

EXPORT(void, sceKernelAtomicSet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicSet8, store, value);
    std::atomic_ref(*store).store(value);
}

EXPORT(SceInt16, sceKernelAtomicSubAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicSubAndGet16, store, value);
    return wrap_sub(std::atomic_ref(*store).fetch_sub(value), value);
}

EXPORT(SceInt32, sceKernelAtomicSubAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicSubAndGet32, store, value);
    return wrap_sub(std::atomic_ref(*store).fetch_sub(value), value);
}

EXPORT(SceInt64, sceKernelAtomicSubAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicSubAndGet64, store, value);
    return wrap_sub(std::atomic_ref(*store).fetch_sub(value), value);
}

EXPORT(SceInt8, sceKernelAtomicSubAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicSubAndGet8, store, value);
    return wrap_sub(std::atomic_ref(*store).fetch_sub(value), value);
}

EXPORT(SceInt16, sceKernelAtomicXorAndGet16, SceInt16 *store, SceInt16 value) {
    TRACY_FUNC(sceKernelAtomicXorAndGet16, store, value);
    return static_cast<SceInt16>(std::atomic_ref(*store).fetch_xor(value) ^ value);
}

EXPORT(SceInt32, sceKernelAtomicXorAndGet32, SceInt32 *store, SceInt32 value) {
    TRACY_FUNC(sceKernelAtomicXorAndGet32, store, value);
    return static_cast<SceInt32>(std::atomic_ref(*store).fetch_xor(value) ^ value);
}

EXPORT(SceInt64, sceKernelAtomicXorAndGet64, SceInt64 *store, SceInt64 value) {
    TRACY_FUNC(sceKernelAtomicXorAndGet64, store, value);
    return static_cast<SceInt64>(std::atomic_ref(*store).fetch_xor(value) ^ value);
}

EXPORT(SceInt8, sceKernelAtomicXorAndGet8, SceInt8 *store, SceInt8 value) {
    TRACY_FUNC(sceKernelAtomicXorAndGet8, store, value);
    return static_cast<SceInt8>(std::atomic_ref(*store).fetch_xor(value) ^ value);
}

EXPORT(int, sceKernelBacktrace) {
    TRACY_FUNC(sceKernelBacktrace);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelBacktraceSelf) {
    TRACY_FUNC(sceKernelBacktraceSelf);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCallModuleExit) {
    TRACY_FUNC(sceKernelCallModuleExit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCallWithChangeStack) {
    TRACY_FUNC(sceKernelCallWithChangeStack);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelCancelEvent, SceUID eventId, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelEvent, eventId, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelEvent, eventId, pNumWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelEventFlag, SceUID event_id, SceUInt pattern, Ptr<SceUInt32> num_wait_thread) {
    TRACY_FUNC(sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
    return CALL_EXPORT(_sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
}

EXPORT(SceInt32, sceKernelCancelEventWithSetPattern, SceUID eventId, SceUInt32 setPattern, SceUInt64 userData, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelEventWithSetPattern, eventId, setPattern, userData, pNumWaitThreads);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCancelEventWithSetPattern_opt> options = Ptr<SceKernelCancelEventWithSetPattern_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCancelEventWithSetPattern_opt)));
    options.get(emuenv.mem)->userData = userData;
    options.get(emuenv.mem)->pNumWaitThreads = pNumWaitThreads;
    const SceInt32 res = CALL_EXPORT(_sceKernelCancelEventWithSetPattern, eventId, setPattern, options);
    thread->cpu->stack_free(sizeof(SceKernelCancelEventWithSetPattern_opt));
    return res;
}

EXPORT(SceInt32, sceKernelCancelMsgPipe, SceUID msgPipeId, SceUInt32 *pNumSendWaitThreads, SceUInt32 *pNumReceiveWaitThreads) {
    TRACY_FUNC(sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
    return CALL_EXPORT(_sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelMutex, SceUID mutexId, SceInt32 newCount, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelRWLock, SceUID rwLockId, SceUInt32 *pNumReadWaitThreads, SceUInt32 *pNumWriteWaitThreads, SceInt32 flag) {
    TRACY_FUNC(sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
    return CALL_EXPORT(_sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
}

EXPORT(int, sceKernelCancelSema, SceUID semaId, SceInt32 setCount, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelSema, semaId, setCount, pNumWaitThreads);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem) || !pNumWaitThreads)
        return CALL_EXPORT(_sceKernelCancelSema, semaId, setCount, pNumWaitThreads.get(mem));
    SceUInt32 count = 0;
    if (!threadmgr::copy_sync_guest_bytes(mem, pNumWaitThreads.address(), &count, sizeof(count), false))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceInt32 result = CALL_EXPORT(_sceKernelCancelSema, semaId, setCount, &count);
    if (!threadmgr::copy_sync_guest_bytes(mem, pNumWaitThreads.address(), &count, sizeof(count), true))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

EXPORT(SceInt32, sceKernelCancelTimer, SceUID timerId, SceUInt32 *pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelTimer, timerId, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelTimer, timerId, pNumWaitThreads);
}

EXPORT(int, sceKernelChangeCurrentThreadAttr, SceUInt clear_attr, SceUInt set_attr) {
    TRACY_FUNC(sceKernelChangeCurrentThreadAttr, clear_attr, set_attr);
    // A Vita takes only these, and thread info doesn't show a change to either
    constexpr SceUInt32 CHANGEABLE_ATTRS = SCE_KERNEL_THREAD_ATTR_NOUSE_VFP | SCE_KERNEL_THREAD_ATTR_USER;
    if ((clear_attr | set_attr) & ~CHANGEABLE_ATTRS)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ATTR);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCheckThreadStack) {
    TRACY_FUNC(sceKernelCheckThreadStack);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    int stack_size = thread->cpu->get_sp() - (thread->stack.get());
    if (stack_size < 0 || stack_size > thread->stack_size)
        stack_size = 0;
    return stack_size;
}

EXPORT(int, sceKernelCloseModule) {
    TRACY_FUNC(sceKernelCloseModule);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceKernelCreateCond, const char *pName, SceUInt32 attr, SceUID mutexId, const SceKernelCondOptParam *pOptParam) {
    TRACY_FUNC(sceKernelCreateCond, pName, attr, mutexId, pOptParam);
    return CALL_EXPORT(_sceKernelCreateCond, pName, attr, mutexId, pOptParam);
}

EXPORT(int, sceKernelCreateEventFlag, const char *name, unsigned int attr, unsigned int flags, SceKernelEventFlagOptParam *opt) {
    TRACY_FUNC(sceKernelCreateEventFlag, name, attr, flags, opt);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const Address lr = thread && thread->cpu ? thread->cpu->get_lr() : 0;
    const auto caller_module = thread && thread->cpu ? emuenv.kernel.find_module_by_addr(thread->cpu->mem, lr) : nullptr;
    const int result = CALL_EXPORT(_sceKernelCreateEventFlag, name, attr, flags, opt);
    if (caller_module && caller_module->info.module_name == "SceRegistryMgr")
        LOG_WARN("SceRegistryMgr event flag creation returned {} (LR {})", log_hex(result), log_hex(lr));
    return result;
}

EXPORT(int, sceKernelCreateLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<const char> name, SceUInt attr, Ptr<SceKernelLwMutexWork> workarea_mutex, Ptr<SceKernelLwCondOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateLwCond, workarea, name, attr, workarea_mutex, opt_param);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    std::string name_copy;
    const char *host_name = name.get(mem);
    uint64_t workarea_pin = 0;
    uint64_t mutex_pin = 0;
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        if (!name || !workarea || !workarea_mutex) {
            LOG_ERROR("Secondary lightweight condition requires a name and both work areas");
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (!threadmgr::copy_lw_mutex_name(mem, name, name_copy)) {
            LOG_ERROR("Invalid or unterminated secondary lightweight condition name at {}", log_hex(name.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        const GuestMemoryRange workarea_range{ workarea.address(), sizeof(SceKernelLwCondWork) };
        const GuestMemoryRange mutex_range{ workarea_mutex.address(), sizeof(SceKernelLwMutexWork) };
        workarea_pin = pin_guest_memory(mem, std::span(&workarea_range, 1));
        if (!workarea_pin) {
            LOG_ERROR("Invalid secondary lightweight condition work area at {}", log_hex(workarea.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        mutex_pin = pin_guest_memory(mem, std::span(&mutex_range, 1));
        if (!mutex_pin) {
            unpin_guest_memory(mem, workarea_pin);
            LOG_ERROR("Invalid secondary lightweight mutex work area at {}", log_hex(workarea_mutex.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        host_name = name_copy.c_str();
    }

    Ptr<SceKernelCreateLwCond_opt> options = Ptr<SceKernelCreateLwCond_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateLwCond_opt)));
    SceKernelCreateLwCond_opt *options_data = options.get(mem);
    if (!options_data) {
        if (mutex_pin)
            unpin_guest_memory(mem, mutex_pin);
        if (workarea_pin)
            unpin_guest_memory(mem, workarea_pin);
        LOG_ERROR("Could not allocate lightweight condition options on thread {}'s stack", thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    *options_data = {};
    options_data->workarea_mutex = workarea_mutex;
    options_data->opt_param = opt_param;
    const int res = CALL_EXPORT(_sceKernelCreateLwCond, workarea, host_name, attr, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateLwCond_opt));
    if (mutex_pin)
        unpin_guest_memory(mem, mutex_pin);
    if (workarea_pin)
        unpin_guest_memory(mem, workarea_pin);
    return res;
}

EXPORT(int, sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelLwMutexOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateLwMutex, workarea, name, attr, init_count, opt_param);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        return CALL_EXPORT(_sceKernelCreateLwMutex, workarea, name.get(mem), attr, init_count, opt_param);

    if (!name || !workarea) {
        LOG_ERROR("Secondary lightweight mutex requires a name and a work area");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    std::string name_copy;
    if (!threadmgr::copy_lw_mutex_name(mem, name, name_copy)) {
        LOG_ERROR("Invalid or unterminated secondary lightweight mutex name at {}", log_hex(name.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const GuestMemoryRange range{ workarea.address(), sizeof(SceKernelLwMutexWork) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("Invalid secondary lightweight mutex work area at {}", log_hex(workarea.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const int result = CALL_EXPORT(_sceKernelCreateLwMutex, workarea, name_copy.c_str(), attr, init_count, opt_param);
    unpin_guest_memory(mem, pin);
    return result;
}

EXPORT(int, sceKernelCreateMsgPipe, Ptr<const char> name, uint32_t type, uint32_t attr, SceSize bufSize, Ptr<const SceKernelCreateMsgPipeOpt> opt) {
    TRACY_FUNC(sceKernelCreateMsgPipe, name, type, attr, bufSize, opt);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    std::string name_copy;
    const char *host_name = name.get(mem);
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        if (!threadmgr::copy_lw_mutex_name(mem, name, name_copy)) {
            LOG_ERROR("Invalid or unterminated secondary message-pipe name at {}", log_hex(name.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        host_name = name_copy.c_str();
    }

    if (const SceInt32 error = MsgPipe::check_create(host_name, type, attr, bufSize))
        return RET_ERROR(error);

    const auto creator_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!creator_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const auto msgpipe = std::make_shared<MsgPipe>(attr, host_name, bufSize, *creator_pid);
    return emuenv.kernel.objects.add(msgpipe, emuenv.kernel.get_next_uid());
}

EXPORT(int, sceKernelCreateMsgPipeWithLR) {
    TRACY_FUNC(sceKernelCreateMsgPipeWithLR);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCreateMutex, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateMutex, name, attr, init_count, opt_param);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const Address lr = thread->cpu->get_lr();
        const auto caller_module = emuenv.kernel.find_module_by_addr(mem, lr);
        const int result = CALL_EXPORT(_sceKernelCreateMutex, name.get(mem), attr, init_count, opt_param);
        if (caller_module && std::strcmp(caller_module->info.module_name, "SceRegistryMgr") == 0)
            LOG_WARN("SceRegistryMgr mutex creation returned {} (LR {})", log_hex(result), log_hex(lr));
        return result;
    }
    std::string name_copy;
    if (!threadmgr::copy_lw_mutex_name(mem, name, name_copy)) {
        LOG_ERROR("Invalid or unterminated secondary mutex name at {}", log_hex(name.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    return CALL_EXPORT(_sceKernelCreateMutex, name_copy.c_str(), attr, init_count, opt_param);
}

EXPORT(SceUID, sceKernelCreateRWLock, const char *name, SceUInt32 attr, SceKernelMutexOptParam *opt_param) {
    TRACY_FUNC(sceKernelCreateRWLock, name, attr, opt_param);
    return CALL_EXPORT(_sceKernelCreateRWLock, name, attr, opt_param);
}

EXPORT(SceUID, sceKernelCreateSema, Ptr<const char> name, SceUInt attr, int initVal, int maxVal, Ptr<SceKernelSemaOptParam> option) {
    TRACY_FUNC(sceKernelCreateSema, name, attr, initVal, maxVal, option);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    std::string name_copy;
    const char *host_name = name.get(mem);
    if (!emuenv.kernel.is_primary_address_space(mem)) {
        if (!threadmgr::copy_lw_mutex_name(mem, name, name_copy))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        host_name = name_copy.c_str();
    }

    Ptr<SceKernelCreateSema_opt> options = Ptr<SceKernelCreateSema_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateSema_opt)));
    options.get(mem)->maxVal = maxVal;
    options.get(mem)->option = option;
    int res = CALL_EXPORT(_sceKernelCreateSema, host_name, attr, initVal, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateSema_opt));
    return res;
}

EXPORT(int, sceKernelCreateSema_16XX, Ptr<const char> name, SceUInt attr, int initVal, int maxVal, Ptr<SceKernelSemaOptParam> option) {
    TRACY_FUNC(sceKernelCreateSema_16XX, name, attr, initVal, maxVal, option);
    return CALL_EXPORT(sceKernelCreateSema, name, attr, initVal, maxVal, option);
}

EXPORT(SceUID, sceKernelCreateSimpleEvent, const char *name, SceUInt32 attr, SceUInt32 init_pattern, const SceKernelSimpleEventOptParam *pOptParam) {
    TRACY_FUNC(sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
    return CALL_EXPORT(_sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
}

EXPORT(SceUID, sceKernelCreateThread, const char *name, SceKernelThreadEntry entry, int init_priority, int stack_size, SceUInt attr, int cpu_affinity_mask, Ptr<SceKernelThreadOptParam> option) {
    TRACY_FUNC(sceKernelCreateThread, name, entry, init_priority, stack_size, attr, cpu_affinity_mask, option);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    auto options = Ptr<SceKernelCreateThread_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateThread_opt))).get(thread->cpu->mem);
    options->stack_size = stack_size;
    options->attr = attr;
    options->cpu_affinity_mask = cpu_affinity_mask;
    options->option = option;
    SceUID res = CALL_EXPORT(sceKernelCreateThreadForUser, name, entry, init_priority, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateThread_opt));
    return res;
}

EXPORT(SceUID, sceKernelCreateTimer, const char *name, SceUInt32 attr, const uint32_t *opt_params) {
    TRACY_FUNC(sceKernelCreateTimer, name, attr, opt_params);
    return CALL_EXPORT(_sceKernelCreateTimer, name, attr, opt_params);
}

EXPORT(int, sceKernelDeleteLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(sceKernelDeleteLwCond, workarea);
    return CALL_EXPORT(_sceKernelDeleteLwCond, workarea);
}

EXPORT(int, sceKernelDeleteLwMutex, Ptr<SceKernelLwMutexWork> workarea) {
    TRACY_FUNC(sceKernelDeleteLwMutex, workarea);
    return CALL_EXPORT(_sceKernelDeleteLwMutex, workarea);
}

EXPORT(int, sceKernelExitProcess, int res) {
    TRACY_FUNC(sceKernelExitProcess, res);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.is_primary_address_space(thread->cpu->mem)) {
        if (const SceInt32 error = emuenv.kernel.request_process_exit(thread_id, res))
            return RET_ERROR(error);
    } else if (const int error = appmgr_queue_secondary_process_exit(emuenv, thread_id)) {
        return RET_ERROR(error);
    }
    thread->exit(res);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceKernelGetCallbackInfo, SceUID callbackId, Ptr<SceKernelCallbackInfo> pInfo) {
    TRACY_FUNC(sceKernelGetCallbackInfo, callbackId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return CALL_EXPORT(_sceKernelGetCallbackInfo, callbackId, pInfo.get(caller->cpu->mem));
}

EXPORT(SceInt32, sceKernelGetCondInfo, SceUID condId, Ptr<SceKernelCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetCondInfo, condId, pInfo);
    return CALL_EXPORT(_sceKernelGetCondInfo, condId, pInfo);
}

EXPORT(int, sceKernelGetCurrentThreadVfpException) {
    TRACY_FUNC(sceKernelGetCurrentThreadVfpException);
    return emuenv.kernel.get_thread(thread_id)->tls_slot(TLS_VFP_EXCEPTION);
}

EXPORT(SceInt32, sceKernelGetEventFlagInfo, SceUID evfId, Ptr<SceKernelEventFlagInfo> pInfo) {
    TRACY_FUNC(sceKernelGetEventFlagInfo, evfId, pInfo);
    return CALL_EXPORT(_sceKernelGetEventFlagInfo, evfId, pInfo);
}

EXPORT(SceInt32, sceKernelGetEventInfo, SceUID eventId, Ptr<SceKernelEventInfo> pInfo) {
    TRACY_FUNC(sceKernelGetEventInfo, eventId, pInfo);
    return CALL_EXPORT(_sceKernelGetEventInfo, eventId, pInfo);
}

EXPORT(SceInt32, sceKernelGetEventPattern, SceUID event_id, SceUInt32 *get_pattern) {
    TRACY_FUNC(sceKernelGetEventPattern, event_id, get_pattern);
    return CALL_EXPORT(_sceKernelGetEventPattern, event_id, get_pattern);
}

EXPORT(SceInt32, sceKernelGetLwCondInfo, Ptr<SceKernelLwCondWork> workarea, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetLwCondInfo, workarea, pInfo);
    return CALL_EXPORT(_sceKernelGetLwCondInfo, workarea, pInfo);
}

EXPORT(SceInt32, sceKernelGetLwCondInfoById, SceUID lwCondId, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetLwCondInfoById, lwCondId, pInfo);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    // The kernel gets the size apart, 0 without a struct
    const SceSize size = pInfo ? pInfo.get(caller->cpu->mem)->size : 0;
    return CALL_EXPORT(_sceKernelGetLwCondInfoById, lwCondId, pInfo, &size);
}

EXPORT(int, sceKernelGetLwMutexInfoById, SceUID lightweight_mutex_id, Ptr<SceKernelLwMutexInfo> info) {
    TRACY_FUNC(sceKernelGetLwMutexInfoById, lightweight_mutex_id, info);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceSize size = 0;
    if (info) {
        size = info.get(caller->cpu->mem)->size;
    }
    return CALL_EXPORT(_sceKernelGetLwMutexInfoById, lightweight_mutex_id, info, size);
}

EXPORT(int, sceKernelGetLwMutexInfo, Ptr<SceKernelLwMutexWork> workarea, Ptr<SceKernelLwMutexInfo> info) {
    TRACY_FUNC(sceKernelGetLwMutexInfo, workarea, info);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceKernelLwMutexWork *work = workarea.get(caller->cpu->mem);
    if (!work)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return CALL_EXPORT(sceKernelGetLwMutexInfoById, work->uid, info);
}

EXPORT(int, sceKernelGetModuleInfoByAddr, Ptr<void> addr, SceKernelModuleInfo *info) {
    TRACY_FUNC(sceKernelGetModuleInfoByAddr, addr, info);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto mod = emuenv.kernel.find_module_by_addr(caller->cpu->mem, addr.address());
    if (mod) {
        *info = mod->info;
        return SCE_KERNEL_OK;
    }

    return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NOENT);
}

EXPORT(SceInt32, sceKernelGetMsgPipeInfo, SceUID msgPipeId, SceKernelMppInfo *pInfo) {
    TRACY_FUNC(sceKernelGetMsgPipeInfo, msgPipeId, pInfo);
    return CALL_EXPORT(_sceKernelGetMsgPipeInfo, msgPipeId, pInfo);
}

EXPORT(int, sceKernelGetMutexInfo, SceUID mutexId, SceKernelMutexInfo *info) {
    TRACY_FUNC(sceKernelGetMutexInfo, mutexId, info);
    return CALL_EXPORT(_sceKernelGetMutexInfo, mutexId, info);
}

EXPORT(int, sceKernelGetOpenPsId, uint8_t *id) {
    TRACY_FUNC(sceKernelGetOpenPsId, id);
    return CALL_EXPORT(_sceKernelGetOpenPsId, id);
}

EXPORT(int, sceKernelGetPMUSERENR) {
    TRACY_FUNC(sceKernelGetPMUSERENR);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetProcessTime, Ptr<SceUInt64> time) {
    TRACY_FUNC(sceKernelGetProcessTime, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        *time.get(mem) = rtc_get_ticks(emuenv.kernel.base_tick.tick) - emuenv.kernel.start_tick;
        return 0;
    }
    const GuestMemoryRange range{ time.address(), sizeof(SceUInt64) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto elapsed = emuenv.kernel.process_elapsed_time_at(mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    if (!elapsed) {
        unpin_guest_memory(mem, pin);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    bool writable = true;
    {
        const std::lock_guard lock(mem.protect_mutex);
        const uint64_t end = uint64_t(range.address) + range.size;
        for (const auto &[start, segment] : mem.protect_tree) {
            if ((segment.perm == MemPerm::None || segment.perm == MemPerm::ReadOnly)
                && uint64_t(start) < end && uint64_t(start) + segment.size > range.address) {
                writable = false;
                break;
            }
        }
        if (writable) {
            const auto *bytes = reinterpret_cast<const uint8_t *>(&*elapsed);
            for (uint32_t i = 0; i < sizeof(SceUInt64); ++i)
                *Ptr<uint8_t>(time.address() + i).get(mem) = bytes[i];
        }
    }
    unpin_guest_memory(mem, pin);
    if (!writable)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS_PERMISSION);
    return 0;
}

EXPORT(SceUInt32, sceKernelGetProcessTimeLow) {
    TRACY_FUNC(sceKernelGetProcessTimeLow);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceKernelGetProcessTimeLow: unknown thread {}", thread_id);
        return std::numeric_limits<SceUInt32>::max();
    }
    const auto time = emuenv.kernel.process_elapsed_time_at(thread->cpu->mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    return time ? static_cast<SceUInt32>(*time) : std::numeric_limits<SceUInt32>::max();
}

EXPORT(SceUInt64, sceKernelGetProcessTimeWide) {
    TRACY_FUNC(sceKernelGetProcessTimeWide);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("sceKernelGetProcessTimeWide: unknown thread {}", thread_id);
        return std::numeric_limits<SceUInt64>::max();
    }
    const auto time = emuenv.kernel.process_elapsed_time_at(thread->cpu->mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    return time ? *time : std::numeric_limits<SceUInt64>::max();
}

EXPORT(int, sceKernelGetRWLockInfo, SceUID rwlockId, SceKernelRWLockInfo *info) {
    TRACY_FUNC(sceKernelGetRWLockInfo, rwlockId, info);
    return CALL_EXPORT(_sceKernelGetRWLockInfo, rwlockId, info);
}

EXPORT(SceInt32, sceKernelGetSemaInfo, SceUID semaId, Ptr<SceKernelSemaInfo> pInfo) {
    TRACY_FUNC(sceKernelGetSemaInfo, semaId, pInfo);
    return CALL_EXPORT(_sceKernelGetSemaInfo, semaId, pInfo);
}

EXPORT(int, sceKernelGetSystemInfo) {
    TRACY_FUNC(sceKernelGetSystemInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetSystemTime) {
    TRACY_FUNC(sceKernelGetSystemTime);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<Ptr<void>>, sceKernelGetTLSAddr, int key) {
    TRACY_FUNC(sceKernelGetTLSAddr, key);
    return emuenv.kernel.get_thread_tls_addr(thread_id, key);
}

EXPORT(SceInt32, SceLibKernel_BEF71602, SceUID module_id, SceUInt32 library_nid,
    SceUInt32 count, Ptr<const SceUInt32> nids, Ptr<Ptr<void>> entries) {
    TRACY_FUNC(SceLibKernel_BEF71602, module_id, library_nid, count, nids, entries);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    const std::lock_guard<std::mutex> linker_lock(emuenv.kernel.module_linker_mutex);
    const auto module = emuenv.kernel.find_module(mem, module_id);
    if (!module)
        return RET_ERROR(SCE_KERNEL_ERROR_LIBRARYDB_NO_MOD);
    if (!module->linkage_snapshot) {
        LOG_ERROR("SceLibKernel_BEF71602: no linkage snapshot for module {}", module_id);
        return RET_ERROR(SCE_KERNEL_ERROR_LIBRARYDB_NO_LIB);
    }

    const auto &exports = module->linkage_snapshot->exports;
    const auto library = std::find_if(exports.begin(), exports.end(), [library_nid](const auto &entry) {
        return entry.library_nid == library_nid;
    });
    if (library == exports.end())
        return RET_ERROR(SCE_KERNEL_ERROR_LIBRARYDB_NO_LIB);
    if (!count)
        return SCE_KERNEL_OK;

    const uint64_t arrays_size = static_cast<uint64_t>(count) * sizeof(SceUInt32);
    if (!nids || !entries || arrays_size > std::numeric_limits<SceUInt32>::max()
        || !is_valid_addr_len(mem, nids.address(), static_cast<SceUInt32>(arrays_size))
        || !is_valid_addr_len(mem, entries.address(), static_cast<SceUInt32>(arrays_size))) {
        LOG_ERROR("SceLibKernel_BEF71602: invalid NID or output array for {} entries", count);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    if (library->function_count > library->nids.size() || library->function_count > library->entries.size()) {
        LOG_ERROR("SceLibKernel_BEF71602: inconsistent export table for library {}", log_hex(library_nid));
        return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_FUNC_NID);
    }

    for (SceUInt32 requested = 0; requested < count; ++requested) {
        const Address nid_address = nids.address() + requested * sizeof(SceUInt32);
        SceUInt32 requested_nid = 0;
        if (!read_guest_memory(mem, nid_address, &requested_nid, sizeof(requested_nid)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

        size_t index = 0;
        for (; index < library->function_count; ++index) {
            if (requested_nid == library->nids[index])
                break;
        }
        if (index == library->function_count || library->entries[index].address() == 0)
            return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_FUNC_NID);

        const SceUInt32 entry_address = library->entries[index].address();
        const Address output_address = entries.address() + requested * sizeof(SceUInt32);
        if (!write_guest_memory(mem, output_address, &entry_address, sizeof(entry_address)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    return CALL_EXPORT(_sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
}

EXPORT(SceInt32, sceKernelGetThreadCpuAffinityMask2, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadCpuAffinityMask2, thid);
    const SceInt32 affinity = CALL_EXPORT(_sceKernelGetThreadCpuAffinityMask, thid);

    // I guess the difference between this function and sceKernelGetThreadCpuAffinityMask
    // is that if the result is SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT (=0)
    // it gets converted into its real affinity (SCE_KERNEL_CPU_MASK_USER_ALL)
    // either way without this dragon quest builder does not boot
    if (affinity == SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT)
        return SCE_KERNEL_CPU_MASK_USER_ALL;

    return affinity;
}

EXPORT(SceInt32, sceKernelGetThreadCurrentPriority) {
    TRACY_FUNC(sceKernelGetThreadCurrentPriority);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);

    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    return thread->get_priority();
}

EXPORT(int, sceKernelGetThreadEventInfo) {
    TRACY_FUNC(sceKernelGetThreadEventInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetThreadExitStatus, SceUID thid, SceInt32 *pExitStatus) {
    TRACY_FUNC(sceKernelGetThreadExitStatus, thid, pExitStatus);
    return CALL_EXPORT(_sceKernelGetThreadExitStatus, thid, pExitStatus);
}

EXPORT(int, sceKernelGetThreadId) {
    TRACY_FUNC(sceKernelGetThreadId);
    return thread_id;
}

EXPORT(SceInt32, sceKernelGetThreadInfo, SceUID threadId, Ptr<SceKernelThreadInfo> pInfo) {
    TRACY_FUNC(sceKernelGetThreadInfo, threadId, pInfo);
    return CALL_EXPORT(_sceKernelGetThreadInfo, threadId, pInfo);
}

EXPORT(int, sceKernelGetThreadRunStatus) {
    TRACY_FUNC(sceKernelGetThreadRunStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetTimerBase, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(sceKernelGetTimerBase, timer_handle, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    uint64_t base;
    if (!timer || timer->get_base(base) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;

    *time = base ? emuenv.kernel.process_time_at(base) : 0;

    return 0;
}

EXPORT(SceInt32, sceKernelGetTimerEventRemainingTime, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(sceKernelGetTimerEventRemainingTime, timer_handle, time);
    return CALL_EXPORT(_sceKernelGetTimerEventRemainingTime, timer_handle, time);
}

EXPORT(SceInt32, sceKernelGetTimerInfo, SceUID timer_handle, Ptr<SceKernelTimerInfo> pInfo) {
    TRACY_FUNC(sceKernelGetTimerInfo, timer_handle, pInfo);
    return CALL_EXPORT(_sceKernelGetTimerInfo, timer_handle, pInfo);
}

EXPORT(int, sceKernelGetTimerTime, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(sceKernelGetTimerTime, timer_handle, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const TimerPtr timer = emuenv.kernel.objects.find<Timer>(timer_handle);
    uint64_t count;
    if (!timer || timer->get_time(count) != SCE_KERNEL_OK)
        return SCE_KERNEL_ERROR_UNKNOWN_TIMER_ID;

    *time = count;

    return 0;
}

EXPORT(SceUID, sceKernelLoadModule, char *path, int flags, SceKernelLMOption *option) {
    TRACY_FUNC(sceKernelLoadModule, path, flags, option);
    return CALL_EXPORT(_sceKernelLoadModule, path, flags, option);
}

EXPORT(SceUID, sceKernelLoadStartModule, const char *moduleFileName, SceSize args, Ptr<const void> argp, SceUInt32 flags, const SceKernelLMOption *pOpt, int *pRes) {
    TRACY_FUNC(sceKernelLoadStartModule, moduleFileName, args, argp, flags, pOpt, pRes);
    return CALL_EXPORT(_sceKernelLoadStartModule, moduleFileName, args, argp, flags, pOpt, pRes);
}

EXPORT(int, sceKernelLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count, unsigned int *ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutex, workarea, lock_count, ptimeout);
    return CALL_EXPORT(_sceKernelLockLwMutex, workarea, lock_count, ptimeout);
}

EXPORT(int, sceKernelLockLwMutex_0, Ptr<SceKernelLwMutexWork> workarea, int lock_count, unsigned int *ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutex_0, workarea, lock_count, ptimeout);
    return CALL_EXPORT(_sceKernelLockLwMutex, workarea, lock_count, ptimeout);
}

EXPORT(int, sceKernelLockLwMutexCB, Ptr<SceKernelLwMutexWork> workarea, int lock_count, unsigned int *ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutexCB, workarea, lock_count, ptimeout);
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const auto mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, workarea);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);
    // A Vita takes a lightweight mutex no other thread holds in user code, which runs no callbacks
    const SceInt32 taken = mutex->try_acquire(mem, thread, lock_count);
    if (taken != SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN)
        return taken;
    SceUInt32 time_left = ptimeout ? *ptimeout : 0;
    const SceInt32 result = mutex->acquire(mem, thread, lock_count, ptimeout ? &time_left : nullptr, true);
    if (ptimeout)
        *ptimeout = time_left;
    return result;
}

EXPORT(int, sceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockMutex, mutexid, lock_count, timeout);
    return CALL_EXPORT(_sceKernelLockMutex, mutexid, lock_count, timeout);
}

EXPORT(SceInt32, sceKernelLockMutexCB, SceUID mutexId, SceInt32 lockCount, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
    return CALL_EXPORT(_sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
}

EXPORT(SceInt32, sceKernelLockReadRWLock, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelLockReadRWLock, lock_id, timeout);
    return CALL_EXPORT(_sceKernelLockReadRWLock, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockReadRWLockCB, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelLockReadRWLockCB, lock_id, timeout);
    return CALL_EXPORT(_sceKernelLockReadRWLockCB, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockWriteRWLock, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelLockWriteRWLock, lock_id, timeout);
    return CALL_EXPORT(_sceKernelLockWriteRWLock, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockWriteRWLockCB, SceUID lock_id, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelLockWriteRWLockCB, lock_id, timeout);
    return CALL_EXPORT(_sceKernelLockWriteRWLockCB, lock_id, timeout);
}

EXPORT(SceUID, sceKernelOpenModule, const char *moduleFileName, SceSize args, Ptr<const void> argp, SceUInt32 flags, const SceKernelLMOption *pOpt, int *pRes) {
    TRACY_FUNC(sceKernelOpenModule, moduleFileName, args, argp, flags, pOpt, pRes);
    return CALL_EXPORT(_sceKernelLoadStartModule, moduleFileName, args, argp, flags, pOpt, pRes);
}

EXPORT(int, sceKernelPMonThreadGetCounter) {
    TRACY_FUNC(sceKernelPMonThreadGetCounter);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelPollEvent, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data) {
    TRACY_FUNC(sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
    return CALL_EXPORT(_sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
}

EXPORT(int, sceKernelPollEventFlag, SceUID event_id, unsigned int flags, unsigned int wait, unsigned int *outBits) {
    TRACY_FUNC(sceKernelPollEventFlag, event_id, flags, wait, outBits);
    return CALL_EXPORT(_sceKernelPollEventFlag, event_id, flags, wait, outBits);
}

EXPORT(int, sceKernelPrintBacktrace) {
    TRACY_FUNC(sceKernelPrintBacktrace);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelPulseEventWithNotifyCallback) {
    TRACY_FUNC(sceKernelPulseEventWithNotifyCallback);
    return UNIMPLEMENTED();
}

// Returns the error the pieces of a message pipe vector call get, or SCE_KERNEL_OK
static SceInt32 check_msg_pipe_vector(const MsgPipeVector *vectors, SceUInt32 count) {
    if (!vectors)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (count == 0)
        return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
    for (SceUInt32 i = 0; i < count; i++) {
        // Even an empty piece needs a buffer
        if (!vectors[i].base)
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    return SCE_KERNEL_OK;
}

static SceInt32 receive_msg_pipe(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID msgPipeId, std::span<const MsgPipeVector> pieces, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout, bool callbacks) {
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    return msgpipe->receive(thread, waitMode, pieces, pResult, pTimeout, callbacks);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipe, SceUID msgPipeId, Ptr<void> pRecvBuf, SceSize recvSize, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipe, msgPipeId, pRecvBuf, recvSize, waitMode, pResult, pTimeout);
    const MsgPipeVector piece{ pRecvBuf, recvSize };
    return receive_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { &piece, 1 }, waitMode, pResult, pTimeout, false);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeCB, SceUID msgPipeId, Ptr<void> pRecvBuf, SceSize recvSize, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeCB, msgPipeId, pRecvBuf, recvSize, waitMode, pResult, pTimeout);
    const MsgPipeVector piece{ pRecvBuf, recvSize };
    return receive_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { &piece, 1 }, waitMode, pResult, pTimeout, true);
}

static SceInt32 receive_msg_pipe_vector(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout, bool callbacks) {
    if (const SceInt32 error = check_msg_pipe_vector(vectors, count))
        return RET_ERROR(error);
    return receive_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { vectors, count }, waitMode, pResult, pTimeout, callbacks);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeVector, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    return receive_msg_pipe_vector(emuenv, export_name, thread_id, msgPipeId, vectors, count, waitMode, pResult, pTimeout, false);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeVectorCB, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeVectorCB, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    return receive_msg_pipe_vector(emuenv, export_name, thread_id, msgPipeId, vectors, count, waitMode, pResult, pTimeout, true);
}

EXPORT(int, sceKernelRegisterThreadEventHandler, const char *name, SceUID thread_mask, SceUInt32 mask, Ptr<const void> handler, Address common) {
    TRACY_FUNC(sceKernelRegisterThreadEventHandler, name, thread_mask, mask, handler, common);
    sceKernelRegisterThreadEventHandlerOpt handler_opt = {
        .handler = handler,
        .common = common
    };
    return CALL_EXPORT(_sceKernelRegisterThreadEventHandler, name, thread_mask, mask, &handler_opt);
}

static SceInt32 send_msg_pipe(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID msgPipeId, std::span<const MsgPipeVector> pieces, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout, bool callbacks) {
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const SceInt32 result = msgpipe->send(thread, waitMode, pieces, pResult, pTimeout, callbacks);
    return result;
}

EXPORT(SceInt32, sceKernelSendMsgPipe, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipe, msgPipeId, pSendBuf, sendSize, waitMode, pResult, pTimeout);
    const MsgPipeVector piece{ pSendBuf.cast<void>(), sendSize };
    return send_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { &piece, 1 }, waitMode, pResult, pTimeout, false);
}

EXPORT(SceInt32, sceKernelSendMsgPipeCB, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeCB, msgPipeId, pSendBuf, sendSize, waitMode, pResult, pTimeout);
    const MsgPipeVector piece{ pSendBuf.cast<void>(), sendSize };
    return send_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { &piece, 1 }, waitMode, pResult, pTimeout, true);
}

static SceInt32 send_msg_pipe_vector(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout, bool callbacks) {
    if (const SceInt32 error = check_msg_pipe_vector(vectors, count))
        return RET_ERROR(error);
    return send_msg_pipe(emuenv, export_name, thread_id, msgPipeId, { vectors, count }, waitMode, pResult, pTimeout, callbacks);
}

EXPORT(SceInt32, sceKernelSendMsgPipeVector, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    return send_msg_pipe_vector(emuenv, export_name, thread_id, msgPipeId, vectors, count, waitMode, pResult, pTimeout, false);
}

EXPORT(SceInt32, sceKernelSendMsgPipeVectorCB, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeVectorCB, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    return send_msg_pipe_vector(emuenv, export_name, thread_id, msgPipeId, vectors, count, waitMode, pResult, pTimeout, true);
}

EXPORT(int, sceKernelSetEventWithNotifyCallback) {
    TRACY_FUNC(sceKernelSetEventWithNotifyCallback);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelSetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    return CALL_EXPORT(_sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
}

EXPORT(int, sceKernelSetTimerEvent, SceUID timer_handle, SceInt32 type, Ptr<SceKernelSysClock> interval, SceInt32 repeats) {
    TRACY_FUNC(sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
    return CALL_EXPORT(_sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
}

EXPORT(SceInt32, sceKernelSetTimerTime, SceUID timer_handle, SceKernelSysClock *time) {
    TRACY_FUNC(sceKernelSetTimerTime, timer_handle, time);
    return CALL_EXPORT(_sceKernelSetTimerTime, timer_handle, time);
}

EXPORT(int, sceKernelSignalLwCond, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(sceKernelSignalLwCond, workarea);
    return CALL_EXPORT(_sceKernelSignalLwCond, workarea);
}

EXPORT(int, sceKernelSignalLwCondAll, Ptr<SceKernelLwCondWork> workarea) {
    TRACY_FUNC(sceKernelSignalLwCondAll, workarea);
    return CALL_EXPORT(_sceKernelSignalLwCondAll, workarea);
}

EXPORT(int, sceKernelSignalLwCondTo, Ptr<SceKernelLwCondWork> workarea, SceUID thread_target) {
    TRACY_FUNC(sceKernelSignalLwCondTo, workarea, thread_target);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceKernelLwCondWork *work = workarea.get(thread->cpu->mem);
    if (!work)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceUID condid = work->uid;
    const CondvarPtr condvar = emuenv.kernel.objects.find<LwCond>(condid);
    if (!condvar)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_COND_ID);
    if (!emuenv.kernel.get_thread(thread_target))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return condvar->signal(Condvar::SignalTarget(Condvar::SignalTarget::Type::Specific, thread_target));
}

EXPORT(int, sceKernelStackChkFail) {
    TRACY_FUNC(sceKernelStackChkFail);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, const SceKernelStartModuleOpt *pOpt, int *pRes) {
    TRACY_FUNC(sceKernelStartModule, uid, args, argp, flags, pOpt, pRes);
    return CALL_EXPORT(_sceKernelStartModule, uid, args, argp, flags, pOpt, pRes);
}

EXPORT(int, sceKernelStartThread, SceUID thid, SceSize arglen, const Ptr<void> argp) {
    TRACY_FUNC(sceKernelStartThread, thid, arglen, argp);
    return CALL_EXPORT(_sceKernelStartThread, thid, arglen, argp);
}

EXPORT(int, sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, const SceKernelStopModuleOpt *pOpt, int *pRes) {
    TRACY_FUNC(sceKernelStopModule, uid, args, argp, flags, pOpt, pRes);
    return CALL_EXPORT(_sceKernelStopModule, uid, args, argp, flags, pOpt, pRes);
}

EXPORT(int, sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, const void *pOpt, int *pRes) {
    TRACY_FUNC(sceKernelStopUnloadModule, uid, args, argp, flags, pOpt, pRes);
    return CALL_EXPORT(_sceKernelStopUnloadModule, uid, args, argp, flags, pOpt, pRes);
}

EXPORT(int, sceKernelTryLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count) {
    TRACY_FUNC(sceKernelTryLockLwMutex, workarea, lock_count);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const MutexPtr mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, workarea);
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID);
    return mutex->try_acquire(mem, thread, lock_count);
}

EXPORT(int, sceKernelTryLockLwMutex_16XX, Ptr<SceKernelLwMutexWork> workarea, int lock_count) {
    TRACY_FUNC(sceKernelTryLockLwMutex_16XX, workarea, lock_count);
    return CALL_EXPORT(sceKernelTryLockLwMutex, workarea, lock_count);
}

EXPORT(int, sceKernelTryReceiveMsgPipe, SceUID msgpipe_id, Ptr<void> recv_buf, SceSize msg_size, SceUInt32 wait_mode, SceSize *result) {
    TRACY_FUNC(sceKernelTryReceiveMsgPipe, msgpipe_id, recv_buf, msg_size, wait_mode, result);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgpipe_id);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const MsgPipeVector piece{ recv_buf, msg_size };
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const SceInt32 status = msgpipe->try_receive(thread, wait_mode, { &piece, 1 }, result);
    return status;
}

EXPORT(SceInt32, sceKernelTryReceiveMsgPipeVector, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult) {
    TRACY_FUNC(sceKernelTryReceiveMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult);
    if (const SceInt32 error = check_msg_pipe_vector(vectors, count))
        return RET_ERROR(error);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const std::span<const MsgPipeVector> pieces{ vectors, count };
    const SceInt32 result = msgpipe->try_receive(thread, waitMode, pieces, pResult);
    return result;
}

EXPORT(int, sceKernelTrySendMsgPipe, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, SceSize *pResult) {
    TRACY_FUNC(sceKernelTrySendMsgPipe, msgPipeId, pSendBuf, sendSize, waitMode, pResult);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const MsgPipeVector piece{ pSendBuf.cast<void>(), sendSize };
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const SceInt32 result = msgpipe->try_send(thread, waitMode, { &piece, 1 }, pResult);
    return result;
}

EXPORT(SceInt32, sceKernelTrySendMsgPipeVector, SceUID msgPipeId, const MsgPipeVector *vectors, SceUInt32 count, SceUInt32 waitMode, SceSize *pResult) {
    TRACY_FUNC(sceKernelTrySendMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult);
    if (const SceInt32 error = check_msg_pipe_vector(vectors, count))
        return RET_ERROR(error);
    const MsgPipePtr msgpipe = emuenv.kernel.objects.find<MsgPipe>(msgPipeId);
    if (!msgpipe)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_MSG_PIPE_ID);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    const std::span<const MsgPipeVector> pieces{ vectors, count };
    const SceInt32 result = msgpipe->try_send(thread, waitMode, pieces, pResult);
    return result;
}

EXPORT(int, sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt) {
    TRACY_FUNC(sceKernelUnloadModule, uid, flags, pOpt);
    return CALL_EXPORT(_sceKernelUnloadModule, uid, flags, pOpt);
}

EXPORT(int, sceKernelUnlockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex, workarea, unlock_count);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (!workarea)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const MutexPtr mutex = threadmgr::find_lw_mutex(emuenv.kernel, *thread, workarea);
    // A delete clears the owner in the work area, so a Vita reports the unlock as not owned
    if (!mutex)
        return RET_ERROR(SCE_KERNEL_ERROR_LW_MUTEX_NOT_OWNED);
    return mutex->release(mem, thread, unlock_count);
}

EXPORT(int, sceKernelUnlockLwMutex_0, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex_0, workarea, unlock_count);
    return CALL_EXPORT(sceKernelUnlockLwMutex, workarea, unlock_count);
}

EXPORT(int, sceKernelUnlockLwMutex2, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex2, workarea, unlock_count);
    return CALL_EXPORT(sceKernelUnlockLwMutex, workarea, unlock_count);
}

EXPORT(SceInt32, sceKernelWaitCond, SceUID condId, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelWaitCond, condId, pTimeout);
    return CALL_EXPORT(_sceKernelWaitCond, condId, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitCondCB, SceUID condId, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelWaitCondCB, condId, pTimeout);
    return CALL_EXPORT(_sceKernelWaitCondCB, condId, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitEvent, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelWaitEvent, event_id, bit_pattern, result_pattern, user_data, timeout);
    return CALL_EXPORT(_sceKernelWaitEvent, event_id, bit_pattern, result_pattern, user_data, timeout);
}

EXPORT(SceInt32, sceKernelWaitEventCB, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, user_data, timeout);
    return CALL_EXPORT(_sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, user_data, timeout);
}

EXPORT(SceInt32, sceKernelWaitEventFlag, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, SceUInt32 *pResultPat, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelWaitEventFlag, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    return CALL_EXPORT(_sceKernelWaitEventFlag, evfId, bitPattern, waitMode, pResultPat, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitEventFlagCB, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, SceUInt32 *pResultPat, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    return CALL_EXPORT(_sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, pResultPat, pTimeout);
}

EXPORT(int, sceKernelWaitException) {
    TRACY_FUNC(sceKernelWaitException);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitExceptionCB) {
    TRACY_FUNC(sceKernelWaitExceptionCB);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitLwCond, Ptr<SceKernelLwCondWork> workarea, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelWaitLwCond, workarea, timeout);
    return CALL_EXPORT(_sceKernelWaitLwCond, workarea, timeout);
}

EXPORT(SceInt32, sceKernelWaitLwCondCB, Ptr<SceKernelLwCondWork> pWork, SceUInt32 *pTimeout) {
    TRACY_FUNC(sceKernelWaitLwCondCB, pWork, pTimeout);
    return CALL_EXPORT(_sceKernelWaitLwCondCB, pWork, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitMultipleEvents, SceKernelWaitEvent *events, SceUInt32 count, SceUInt32 mode, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitMultipleEvents, events, count, mode, results, timeout);
    SceKernelWaitMultipleEventsOpt opt{ results, timeout };
    return CALL_EXPORT(_sceKernelWaitMultipleEvents, events, count, mode, &opt);
}

EXPORT(SceInt32, sceKernelWaitMultipleEventsCB, SceKernelWaitEvent *events, SceUInt32 count, SceUInt32 mode, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitMultipleEventsCB, events, count, mode, results, timeout);
    SceKernelWaitMultipleEventsOpt opt{ results, timeout };
    return CALL_EXPORT(_sceKernelWaitMultipleEventsCB, events, count, mode, &opt);
}

static SceInt32 wait_semaphore(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout, bool callbacks) {
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem) || !pTimeout) {
        return callbacks ? CALL_EXPORT(_sceKernelWaitSemaCB, semaId, needCount, pTimeout.get(mem))
                         : CALL_EXPORT(_sceKernelWaitSema, semaId, needCount, pTimeout.get(mem));
    }
    SceUInt32 timeout = 0;
    if (!threadmgr::copy_sync_guest_bytes(mem, pTimeout.address(), &timeout, sizeof(timeout), false))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const SceInt32 result = callbacks ? CALL_EXPORT(_sceKernelWaitSemaCB, semaId, needCount, &timeout)
                                      : CALL_EXPORT(_sceKernelWaitSema, semaId, needCount, &timeout);
    if (!threadmgr::copy_sync_guest_bytes(mem, pTimeout.address(), &timeout, sizeof(timeout), true))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

EXPORT(SceInt32, sceKernelWaitSema, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitSema, semaId, needCount, pTimeout);
    return wait_semaphore(emuenv, thread_id, export_name, semaId, needCount, pTimeout, false);
}

EXPORT(SceInt32, sceKernelWaitSemaCB, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitSemaCB, semaId, needCount, pTimeout);
    return wait_semaphore(emuenv, thread_id, export_name, semaId, needCount, pTimeout, true);
}

EXPORT(int, sceKernelWaitSignal, uint32_t unknown, uint32_t delay, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelWaitSignal, unknown, delay, timeout);
    return CALL_EXPORT(_sceKernelWaitSignal, unknown, delay, timeout);
}

EXPORT(int, sceKernelWaitSignalCB, uint32_t unknown, uint32_t delay, SceUInt32 *timeout) {
    TRACY_FUNC(sceKernelWaitSignalCB, unknown, delay, timeout);
    return CALL_EXPORT(_sceKernelWaitSignalCB, unknown, delay, timeout);
}

EXPORT(int, sceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEnd, thid, stat, timeout);
    return CALL_EXPORT(_sceKernelWaitThreadEnd, thid, stat, timeout);
}

EXPORT(int, sceKernelWaitThreadEndCB, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEndCB, thid, stat, timeout);
    return CALL_EXPORT(_sceKernelWaitThreadEndCB, thid, stat, timeout);
}

EXPORT(int, sceSblACMgrIsGameProgram) {
    TRACY_FUNC(sceSblACMgrIsGameProgram);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Auth1) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Auth1);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Auth2) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Auth2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Auth3) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Auth3);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Auth4) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Auth4);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Auth5) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Auth5);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160BroadCastDecrypt) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160BroadCastDecrypt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160BroadCastEncrypt) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160BroadCastEncrypt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160GetKeys) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160GetKeys);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Init) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Init);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160Shutdown) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160Shutdown);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160UniCastDecrypt) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160UniCastDecrypt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB160UniCastEncrypt) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB160UniCastEncrypt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Auth1) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Auth1);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Auth2) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Auth2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Auth3) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Auth3);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Auth4) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Auth4);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Auth5) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Auth5);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224GetKeys) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224GetKeys);
    return UNIMPLEMENTED();
}

namespace {

struct GcAuthAdhocState {
    std::mutex mutex;
    std::array<uint64_t, 4> random{};
    uint64_t counter = 0;
    bool initialized = false;
};

std::shared_ptr<GcAuthAdhocState> gc_auth_adhoc_state(SceUID process_id) {
    static std::mutex states_mutex;
    static std::unordered_map<SceUID, std::shared_ptr<GcAuthAdhocState>> states;
    const std::lock_guard lock(states_mutex);
    auto &state = states[process_id];
    if (!state)
        state = std::make_shared<GcAuthAdhocState>();
    return state;
}

int generate_gc_auth_random20(std::array<uint64_t, 4> &random) {
    try {
        thread_local std::random_device device;
        thread_local std::mt19937_64 generator(device());
        random[0] = generator();
        random[1] = generator();
        const uint64_t remaining = generator();
        std::memcpy(&random[2], &remaining, sizeof(uint32_t));
    } catch (const std::system_error &error) {
        LOG_ERROR("GcAuthAdhocInitializeState: random source failed: {}", error.what());
        return -1;
    }
    return 0;
}

int initialize_gc_auth_adhoc_state(SceUID process_id) {
    const auto state_ptr = gc_auth_adhoc_state(process_id);
    GcAuthAdhocState &state = *state_ptr;
    std::unique_lock<std::mutex> lock(state.mutex, std::defer_lock);
    try {
        lock.lock();
    } catch (const std::system_error &error) {
        LOG_ERROR("GcAuthAdhocInitializeState: state lock failed: {}", error.what());
        return static_cast<int>(0x808A010Au);
    }
    if (state.initialized)
        return 0;

    state.counter = 0;
    const int random_result = generate_gc_auth_random20(state.random);
    if (random_result != 0)
        return static_cast<int>(0x808A0101u);

    state.initialized = true;
    return 0;
}

int initialize_gc_auth_adhoc_state_for_user(SceUID process_id) {
    return initialize_gc_auth_adhoc_state(process_id);
}

} // namespace

EXPORT(int, sceSblGcAuthMgrAdhocBB224Init) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Init);
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return initialize_gc_auth_adhoc_state_for_user(*process_id);
}

EXPORT(int, sceSblGcAuthMgrAdhocBB224Shutdown) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Shutdown);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrGetMediaIdType01) {
    TRACY_FUNC(sceSblGcAuthMgrGetMediaIdType01);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBCipherFinal) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBCipherFinal);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBCipherInit) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBCipherInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBCipherUpdate) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBCipherUpdate);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBMacFinal) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBMacFinal);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBMacInit) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBMacInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrMsSaveBBMacUpdate) {
    TRACY_FUNC(sceSblGcAuthMgrMsSaveBBMacUpdate);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrPcactActivation) {
    TRACY_FUNC(sceSblGcAuthMgrPcactActivation);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrPcactGetChallenge) {
    TRACY_FUNC(sceSblGcAuthMgrPcactGetChallenge);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrPkgVry) {
    TRACY_FUNC(sceSblGcAuthMgrPkgVry);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrPsmactCreateC1) {
    TRACY_FUNC(sceSblGcAuthMgrPsmactCreateC1);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrPsmactVerifyR1) {
    TRACY_FUNC(sceSblGcAuthMgrPsmactVerifyR1);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrSclkGetData1) {
    TRACY_FUNC(sceSblGcAuthMgrSclkGetData1);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblGcAuthMgrSclkSetData2) {
    TRACY_FUNC(sceSblGcAuthMgrSclkSetData2);
    return UNIMPLEMENTED();
}

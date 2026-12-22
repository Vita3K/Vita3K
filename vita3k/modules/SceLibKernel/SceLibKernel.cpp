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

#include <../SceIofilemgr/SceIofilemgr.h>
#include <../SceKernelModulemgr/SceModulemgr.h>
#include <../SceKernelThreadMgr/SceThreadmgr.h>

#include <cpu/state.h>
#include <dlmalloc.h>
#include <io/functions.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <packages/functions.h>

#include <io/device.h>
#include <io/io.h>
#include <io/types.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <map>
#include <span>
#include <type_traits>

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

// The return address and a padding word that keeps SP 8 byte aligned, which a wait wrapper that
// only forwards to its syscall pushes first. They stay on the caller's stack while the call lasts,
// so the callbacks it runs start below them.
constexpr size_t FORWARD_FRAME_SIZE = 8;
// The bytes of the option block the wait syscalls read
constexpr size_t WAIT_BLOCK_SIZE = 0x10;

VAR_EXPORT(__sce_libcparam) {
    // This variable almost newer used. So I return something that looks good, but not exacly correct.
    return (emuenv.kernel.process_param ? emuenv.kernel.process_param.get(emuenv.mem)->sce_libc_param.address() : 0);
}

VAR_EXPORT(__stack_chk_guard) {
    auto ptr = Ptr<uint32_t>(alloc(emuenv.mem, 4, "__stack_chk_guard"));
    *ptr.get(emuenv.mem) = KernelState::STACK_CHECK_GUARD;
    return ptr.address();
}

VAR_EXPORT(SceKernelStackChkGuard) {
    auto ptr = Ptr<uint32_t>(alloc(emuenv.mem, 4, "SceKernelStackChkGuard"));
    *ptr.get(emuenv.mem) = KernelState::STACK_CHECK_GUARD;
    return ptr.address();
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

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    auto ctx = thread->cpu->get_context();
    LOG_ERROR("{}", ctx.description());

    assert(false); // if this triggers then something is seriously wrong somewhere else

    return UNIMPLEMENTED();
}

EXPORT(int, _sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, Ptr<const char> name, unsigned int attr, int init_count, Ptr<SceKernelLwMutexOptParam> opt_param) {
    TRACY_FUNC(_sceKernelCreateLwMutex, workarea, name, attr, init_count, opt_param);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCreateLwMutex_opt> options = Ptr<SceKernelCreateLwMutex_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateLwMutex_opt)));
    options.get(emuenv.mem)->init_count = init_count;
    options.get(emuenv.mem)->opt_param = opt_param;
    int res = CALL_EXPORT(__sceKernelCreateLwMutex, workarea, name, attr, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateLwMutex_opt));
    return res;
}

EXPORT(int, sceClibAbort) {
    TRACY_FUNC(sceClibAbort);
    return UNIMPLEMENTED();
}

// The formatted text of a print to a descriptor, written in pieces of up to 1024 bytes
struct DescriptorOutput {
    const IOState &io;
    SceUID fd;
    const char *export_name;
    SceSize count;
    std::array<char, 1024> data;
};

// Writes the first size buffered bytes, a negative descriptor writes nothing
static void write_output(DescriptorOutput &output, SceSize size) {
    if (output.fd >= 0)
        write_file(output.fd, output.data.data(), size, output.io, output.export_name);
}

// A full buffer is written when the next character comes, so the NUL the formatter puts last is never written
static void put_output(char character, void *buffer, size_t, size_t) {
    DescriptorOutput &output = *static_cast<DescriptorOutput *>(buffer);
    if (output.count == output.data.size()) {
        write_output(output, output.count);
        output.count = 0;
    }
    output.data[output.count++] = character;
}

// Formats to fd and returns the length of the text, whatever the writes give
static int print_to_descriptor(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, const char *fmt, module::vargs &args) {
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    DescriptorOutput output{ emuenv.io, fd, export_name, 0, {} };
    const int result = utils::_vsnprintf(put_output, reinterpret_cast<char *>(&output), SIZE_MAX, fmt, *thread->cpu, emuenv.mem, args);
    // The last buffered character is the NUL
    if (output.count > 1)
        write_output(output, output.count - 1);
    return result;
}

EXPORT(int, sceClibDprintf, SceUID fd, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibDprintf, fd, fmt);
    return print_to_descriptor(emuenv, thread_id, export_name, fd, fmt, args);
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
    const auto data = src.cast<const uint8_t>().get(emuenv.mem);
    const auto res = static_cast<const uint8_t *>(memchr(data, ch, len));
    return res ? Ptr<void>(src.address() + static_cast<Address>(res - data)) : Ptr<void>();
}

// Compares whole words when both pointers are 4 byte aligned and len is 4 or more, else bytes.
// A differing whole word gives -1 or 1, a differing last word with fewer bytes left gives the
// difference of those bytes read as one big endian number.
EXPORT(int, sceClibMemcmp, Ptr<const uint8_t> s1, Ptr<const uint8_t> s2, SceSize len) {
    TRACY_FUNC(sceClibMemcmp, s1, s2, len);
    if (s1 == s2)
        return 0;
    // The first differing byte, one run of host memory of both sides at a time. Each side's run is
    // looked up again only where it ends.
    SceSize pos = 0;
    SceSize a_end = 0;
    SceSize b_end = 0;
    while (pos < len) {
        if (pos == a_end)
            a_end = pos + host_run_len(emuenv.mem, s1.address() + pos, len - pos);
        if (pos == b_end)
            b_end = pos + host_run_len(emuenv.mem, s2.address() + pos, len - pos);
        const uint32_t run = std::min(a_end, b_end) - pos;
        const std::span a(Ptr<const uint8_t>(s1.address() + pos).get(emuenv.mem), run);
        const std::span b(Ptr<const uint8_t>(s2.address() + pos).get(emuenv.mem), run);
        const uint32_t same = std::ranges::mismatch(a, b).in1 - a.begin();
        pos += same;
        if (same != run)
            break;
    }
    if (pos == len)
        return 0;
    const uint8_t a = *Ptr<const uint8_t>(s1.address() + pos).get(emuenv.mem);
    const uint8_t b = *Ptr<const uint8_t>(s2.address() + pos).get(emuenv.mem);
    if (len < 4 || ((s1.address() | s2.address()) & 3))
        return a - b;
    // The first differing byte decides a whole word, which is read big endian
    const SceSize word = pos & ~3u;
    if (len - word >= 4)
        return a < b ? -1 : 1;
    // An aligned word is in one page, so its bytes before len are too
    const uint8_t *a_word = Ptr<const uint8_t>(s1.address() + word).get(emuenv.mem);
    const uint8_t *b_word = Ptr<const uint8_t>(s2.address() + word).get(emuenv.mem);
    uint32_t a_value = 0;
    uint32_t b_value = 0;
    for (SceSize i = 0; i < len - word; i++) {
        a_value = a_value << 8 | a_word[i];
        b_value = b_value << 8 | b_word[i];
    }
    return static_cast<int>(a_value - b_value);
}

EXPORT(int, sceClibMemcmpConstTime) {
    TRACY_FUNC(sceClibMemcmpConstTime);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMemcpy, Ptr<void> dst, const void *src, SceSize len) {
    TRACY_FUNC(sceClibMemcpy, dst, src, len);
    memcpy(dst.get(emuenv.mem), src, len);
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

    if (dst.address() == src.address()) {
        LOG_ERROR("sceClibMemcpy({},{},{}) src == dst", log_hex_full(src.address()), log_hex_full(dst.address()), len);
        assert(false);
        CALL_EXPORT(sceClibMemcpy, dst, src.get(emuenv.mem), len);
        return dst;
    }
    const auto diff = std::abs(static_cast<int>(src.address() - dst.address()));
    if (len > diff) {
        LOG_ERROR("sceClibMemcpy({},{},{}) src/dst overlap", log_hex_full(src.address()), log_hex_full(dst.address()), len);
        assert(false);
    }
    CALL_EXPORT(sceClibMemcpy, dst, src.get(emuenv.mem), len);
    return dst;
}

EXPORT(Ptr<void>, sceClibMemmove, Ptr<void> dst, const void *src, SceSize len) {
    TRACY_FUNC(sceClibMemmove, dst, src, len);
    memmove(dst.get(emuenv.mem), src, len);
    return dst;
}

EXPORT(int, sceClibMemmoveChk) {
    TRACY_FUNC(sceClibMemmoveChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, sceClibMemset, Ptr<void> dst, int ch, SceSize len) {
    TRACY_FUNC(sceClibMemset, dst, ch, len);
    memset(dst.get(emuenv.mem), ch, len);
    return dst;
}

EXPORT(int, sceClibMemsetChk) {
    TRACY_FUNC(sceClibMemsetChk);
    return UNIMPLEMENTED();
}

// The memory spaces of a PS Vita are a dlmalloc built for 32 bits: a chunk is a multiple of 16
// bytes with a 4 byte header, so it holds the request and 4 bytes rounded up to 16, and the space
// keeps 0x280 bytes of its own state, which a new space reports in use. Vita3K runs the host's
// dlmalloc in the space, whose chunks have 8 byte headers, so it asks it for the usable size a PS
// Vita chunk has. The host chunk for that is 16 bytes bigger and holds 8 bytes more than it.
static constexpr SceSize MSPACE_STATE_SIZE = 0x280;
static constexpr SceSize MSPACE_CHUNK_HEADER = 4;
static constexpr SceSize MSPACE_CHUNK_ALIGN = 16;
// A request this big has no chunk size that fits in 32 bits
static constexpr SceSize MSPACE_REQUEST_MAX = 0xFFFFFFFF - MSPACE_CHUNK_HEADER - MSPACE_CHUNK_ALIGN;
// The host chunk holds this many bytes more than the PS Vita chunk's usable size
static constexpr SceSize MSPACE_HOST_EXTRA = 12;

struct SceClibMspaceStats {
    SceSize capacity;
    // The capacity again
    SceSize capacity_again;
    SceSize peak_in_use;
    SceSize current_in_use;
};

struct MspaceStats {
    SceSize capacity;
    SceSize in_use;
    SceSize peak_in_use;
};

struct MspaceState {
    // The spaces by the address the create returned
    std::map<Address, MspaceStats> spaces;
};

LIBRARY_INIT(SceClibMspace) {
    emuenv.kernel.obj_store.create<MspaceState>();
}

// The usable size of the PS Vita chunk for a request
static SceSize mspace_usable_for(SceSize request) {
    return align(request + MSPACE_CHUNK_HEADER, MSPACE_CHUNK_ALIGN) - MSPACE_CHUNK_HEADER;
}

// The usable size the PS Vita gives the allocation at host address p
static SceSize mspace_usable(void *p) {
    return static_cast<SceSize>(mspace_usable_size(p)) - MSPACE_HOST_EXTRA;
}

// The chunk size the stats count for the allocation at host address p
static SceSize mspace_chunk(void *p) {
    return mspace_usable(p) + MSPACE_CHUNK_HEADER;
}

static void mspace_add(EmuEnvState &emuenv, Address space, void *p) {
    if (!p)
        return;
    auto &spaces = emuenv.kernel.obj_store.get<MspaceState>()->spaces;
    const auto it = spaces.find(space);
    if (it == spaces.end())
        return;
    it->second.in_use += mspace_chunk(p);
    it->second.peak_in_use = std::max(it->second.peak_in_use, it->second.in_use);
}

static void mspace_remove(EmuEnvState &emuenv, Address space, void *p) {
    if (!p)
        return;
    auto &spaces = emuenv.kernel.obj_store.get<MspaceState>()->spaces;
    const auto it = spaces.find(space);
    if (it != spaces.end())
        it->second.in_use -= mspace_chunk(p);
}

EXPORT(Ptr<void>, sceClibMspaceCalloc, Ptr<void> space, uint32_t elements, uint32_t size) {
    TRACY_FUNC(sceClibMspaceCalloc, space, elements, size);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    const uint64_t total = static_cast<uint64_t>(elements) * size;
    if (total > MSPACE_REQUEST_MAX)
        return Ptr<void>();

    void *address = mspace_calloc(space.get(emuenv.mem), 1, mspace_usable_for(static_cast<SceSize>(total)));
    mspace_add(emuenv, space.address(), address);
    return Ptr<void>(address, emuenv.mem);
}

EXPORT(Ptr<void>, sceClibMspaceCreate, Ptr<void> base, uint32_t capacity) {
    TRACY_FUNC(sceClibMspaceCreate, base, capacity);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    mspace space = create_mspace_with_base(base.get(emuenv.mem), capacity, 0);
    const Ptr<void> result(space, emuenv.mem);
    if (space)
        emuenv.kernel.obj_store.get<MspaceState>()->spaces[result.address()] = { capacity, MSPACE_STATE_SIZE, MSPACE_STATE_SIZE };
    return result;
}

EXPORT(uint32_t, sceClibMspaceDestroy, Ptr<void> space) {
    TRACY_FUNC(sceClibMspaceDestroy, space);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    emuenv.kernel.obj_store.get<MspaceState>()->spaces.erase(space.address());
    return static_cast<uint32_t>(destroy_mspace(space.get(emuenv.mem)));
}

EXPORT(void, sceClibMspaceFree, Ptr<void> space, Ptr<void> address) {
    TRACY_FUNC(sceClibMspaceFree, space, address);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);

    mspace_remove(emuenv, space.address(), address.get(emuenv.mem));
    mspace_free(space.get(emuenv.mem), address.get(emuenv.mem));
}

EXPORT(SceBool, sceClibMspaceIsHeapEmpty, Ptr<void> space) {
    TRACY_FUNC(sceClibMspaceIsHeapEmpty, space);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    const auto &spaces = emuenv.kernel.obj_store.get<MspaceState>()->spaces;
    const auto it = spaces.find(space.address());
    return it != spaces.end() && it->second.in_use == MSPACE_STATE_SIZE;
}

EXPORT(Ptr<void>, sceClibMspaceMalloc, Ptr<void> space, uint32_t size) {
    TRACY_FUNC(sceClibMspaceMalloc, space, size);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    if (size > MSPACE_REQUEST_MAX)
        return Ptr<void>();

    void *address = mspace_malloc(space.get(emuenv.mem), mspace_usable_for(size));
    mspace_add(emuenv, space.address(), address);
    return Ptr<void>(address, emuenv.mem);
}

// Fills the stats of a space: its capacity twice, the most it had in use and what it has in use
static void mspace_stats(EmuEnvState &emuenv, Ptr<void> space, Ptr<SceClibMspaceStats> stats) {
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    const auto &spaces = emuenv.kernel.obj_store.get<MspaceState>()->spaces;
    const auto it = spaces.find(space.address());
    if (it == spaces.end() || !stats)
        return;
    *stats.get(emuenv.mem) = { it->second.capacity, it->second.capacity, it->second.peak_in_use, it->second.in_use };
}

EXPORT(void, sceClibMspaceMallocStats, Ptr<void> space, Ptr<SceClibMspaceStats> stats) {
    TRACY_FUNC(sceClibMspaceMallocStats, space, stats);
    mspace_stats(emuenv, space, stats);
}

EXPORT(void, sceClibMspaceMallocStatsFast, Ptr<void> space, Ptr<SceClibMspaceStats> stats) {
    TRACY_FUNC(sceClibMspaceMallocStatsFast, space, stats);
    mspace_stats(emuenv, space, stats);
}

EXPORT(SceSize, sceClibMspaceMallocUsableSize, Ptr<void> pointer) {
    TRACY_FUNC(sceClibMspaceMallocUsableSize, pointer);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    if (!pointer)
        return 0;
    return mspace_usable(pointer.get(emuenv.mem));
}

EXPORT(Ptr<void>, sceClibMspaceMemalign, Ptr<void> space, uint32_t alignment, uint32_t size) {
    TRACY_FUNC(sceClibMspaceMemalign, space, alignment, size);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    if (size > MSPACE_REQUEST_MAX)
        return Ptr<void>();

    void *address = mspace_memalign(space.get(emuenv.mem), alignment, mspace_usable_for(size));
    mspace_add(emuenv, space.address(), address);
    return Ptr<void>(address, emuenv.mem);
}

EXPORT(Ptr<void>, sceClibMspaceRealloc, Ptr<void> space, Ptr<void> address, uint32_t size) {
    TRACY_FUNC(sceClibMspaceRealloc, space, address, size);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    if (size > MSPACE_REQUEST_MAX)
        return Ptr<void>();

    void *old_address = address.get(emuenv.mem);
    const SceSize old_chunk = old_address ? mspace_chunk(old_address) : 0;
    void *new_address = mspace_realloc(space.get(emuenv.mem), old_address, mspace_usable_for(size));
    // A failed realloc keeps the old allocation
    if (new_address) {
        auto &spaces = emuenv.kernel.obj_store.get<MspaceState>()->spaces;
        if (const auto it = spaces.find(space.address()); it != spaces.end())
            it->second.in_use -= old_chunk;
        mspace_add(emuenv, space.address(), new_address);
    }
    return Ptr<void>(new_address, emuenv.mem);
}

EXPORT(Ptr<void>, sceClibMspaceReallocalign, Ptr<void> space, Ptr<void> address, uint32_t size, uint32_t alignment) {
    TRACY_FUNC(sceClibMspaceReallocalign, space, address, size, alignment);
    const std::lock_guard<std::mutex> guard(emuenv.kernel.mutex);
    if (size > MSPACE_REQUEST_MAX)
        return Ptr<void>();

    // A new aligned allocation with the bytes of the old one, which goes
    void *new_address = mspace_memalign(space.get(emuenv.mem), alignment, mspace_usable_for(size));
    if (!new_address)
        return Ptr<void>();
    mspace_add(emuenv, space.address(), new_address);
    if (void *old_address = address.get(emuenv.mem)) {
        memcpy(new_address, old_address, std::min(mspace_usable(old_address), size));
        mspace_remove(emuenv, space.address(), old_address);
        mspace_free(space.get(emuenv.mem), old_address);
    }
    return Ptr<void>(new_address, emuenv.mem);
}

EXPORT(int, sceClibPrintf, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibPrintf, fmt);
    std::vector<char> buffer(KiB(1));

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    const int result = utils::snprintf(buffer.data(), buffer.size(), fmt, *(thread->cpu), emuenv.mem, args);

    if (!result) {
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO("{}", buffer.data());

    return SCE_KERNEL_OK;
}

EXPORT(int, sceClibSnprintf, char *dst, SceSize dst_max_size, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibSnprintf, dst, dst_max_size, fmt);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    const int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), emuenv.mem, args);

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

EXPORT(Ptr<char>, sceClibStrchr, Ptr<const char> str, int ch) {
    TRACY_FUNC(sceClibStrchr, str, ch);
    const char *s = str.get(emuenv.mem);
    const char *res = strchr(s, ch);
    return res ? Ptr<char>(str.address() + static_cast<Address>(res - s)) : Ptr<char>();
}

EXPORT(int, sceClibStrcmp, const char *s1, const char *s2) {
    TRACY_FUNC(sceClibStrcmp, s1, s2);
    return strcmp(s1, s2);
}

EXPORT(int, sceClibStrcpyChk) {
    TRACY_FUNC(sceClibStrcpyChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<char>, sceClibStrlcat, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrlcat, dst, src, len);
    char *res = strncat(dst, src, len);
    return Ptr<char>(res, emuenv.mem);
}

EXPORT(int, sceClibStrlcatChk) {
    TRACY_FUNC(sceClibStrlcatChk);
    return UNIMPLEMENTED();
}

EXPORT(Ptr<char>, sceClibStrlcpy, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrlcpy, dst, src, len);
    char *res = strncpy(dst, src, len);
    return Ptr<char>(res, emuenv.mem);
}

EXPORT(int, sceClibStrlcpyChk) {
    TRACY_FUNC(sceClibStrlcpyChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibStrncasecmp, const char *s1, const char *s2, SceSize len) {
    TRACY_FUNC(sceClibStrncasecmp, s1, s2, len);
#ifdef _WIN32
    return _strnicmp(s1, s2, len);
#else
    return strncasecmp(s1, s2, len);
#endif
}

EXPORT(Ptr<char>, sceClibStrncat, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrncat, dst, src, len);
    char *res = strncat(dst, src, len);
    return Ptr<char>(res, emuenv.mem);
}

EXPORT(int, sceClibStrncatChk) {
    TRACY_FUNC(sceClibStrncatChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceClibStrncmp, const char *s1, const char *s2, SceSize len) {
    TRACY_FUNC(sceClibStrncmp, s1, s2, len);
    return strncmp(s1, s2, len);
}

EXPORT(Ptr<char>, sceClibStrncpy, char *dst, const char *src, SceSize len) {
    TRACY_FUNC(sceClibStrncpy, dst, src, len);
    char *res = strncpy(dst, src, len);
    return Ptr<char>(res, emuenv.mem);
}

EXPORT(int, sceClibStrncpyChk) {
    TRACY_FUNC(sceClibStrncpyChk);
    return UNIMPLEMENTED();
}

EXPORT(uint32_t, sceClibStrnlen, const char *s1, SceSize maxlen) {
    TRACY_FUNC(sceClibStrnlen, s1, maxlen);
    return static_cast<uint32_t>(strnlen(s1, maxlen));
}

EXPORT(Ptr<char>, sceClibStrrchr, Ptr<const char> src, int ch) {
    TRACY_FUNC(sceClibStrrchr, src, ch);
    const char *s = src.get(emuenv.mem);
    const char *res = strrchr(s, ch);
    return res ? Ptr<char>(src.address() + static_cast<Address>(res - s)) : Ptr<char>();
}

EXPORT(Ptr<char>, sceClibStrstr, Ptr<const char> s1, const char *s2) {
    TRACY_FUNC(sceClibStrstr, s1, s2);
    const char *src = s1.get(emuenv.mem);
    const char *res = strstr(src, s2);
    return res ? Ptr<char>(s1.address() + static_cast<Address>(res - src)) : Ptr<char>();
}

EXPORT(int64_t, sceClibStrtoll, const char *str, Ptr<Ptr<char>> endptr, int base) {
    TRACY_FUNC(sceClibStrtoll, str, endptr, base);
    char *end = nullptr;
    const int64_t res = strtoll(str, &end, base);
    // the guest slot is 4 bytes wide, store a guest address instead of the host pointer
    if (endptr)
        *endptr.get(emuenv.mem) = Ptr<char>(end, emuenv.mem);
    return res;
}

// Returns the byte as a signed char, in lower case if it is an ASCII letter
EXPORT(int, sceClibTolower, char ch) {
    TRACY_FUNC(sceClibTolower, ch);
    // Not std::tolower, which is undefined for a negative char and maps more letters in some locales
    const int c = static_cast<signed char>(ch);
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

// Returns the byte as a signed char, in upper case if it is an ASCII letter
EXPORT(int, sceClibToupper, char ch) {
    TRACY_FUNC(sceClibToupper, ch);
    // Not std::toupper, for the same reasons as in sceClibTolower
    const int c = static_cast<signed char>(ch);
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

EXPORT(int, sceClibVdprintf, SceUID fd, const char *fmt, Address list) {
    TRACY_FUNC(sceClibVdprintf, fd, fmt, list);
    module::vargs args(list);
    return print_to_descriptor(emuenv, thread_id, export_name, fd, fmt, args);
}

EXPORT(int, sceClibVprintf, const char *fmt, module::vargs args) {
    TRACY_FUNC(sceClibVprintf, fmt);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    constexpr int dst_max_size = 1024;
    char dst[dst_max_size];
    int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), emuenv.mem, args);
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
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    module::vargs args(list);
    if (!thread) {
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }

    const int result = utils::snprintf(dst, dst_max_size, fmt, *(thread->cpu), emuenv.mem, args);

    // Same as sceClibSnprintf: an empty result is no error, return the length
    if (result < 0) {
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    }

    return result;
}

EXPORT(int, sceClibVsnprintfChk) {
    TRACY_FUNC(sceClibVsnprintfChk);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(sceIoChstat, path, stat, bits);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoChstat, path, stat, bits, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoChstatAsync) {
    TRACY_FUNC(sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(sceIoChstatByFd, fd, stat, bits);
    return CALL_EXPORT(_sceIoChstatByFd, fd, stat, bits);
}

EXPORT(int, sceIoClose2) {
    TRACY_FUNC(sceIoClose2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoCompleteMultiple) {
    TRACY_FUNC(sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDevctl, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    TRACY_FUNC(sceIoDevctl, dev, cmd, indata, inlen, outdata, outlen);
    return devctl_guest(emuenv.mem, emuenv.vita_fs_path, dev.address(), cmd, indata.address(), inlen, outdata.address(), outlen, export_name);
}

EXPORT(int, sceIoDevctlAsync) {
    TRACY_FUNC(sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDopen, Ptr<const char> dir) {
    TRACY_FUNC(sceIoDopen, dir);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoDopen, dir, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(sceIoDread, fd, dir);
    return CALL_EXPORT(_sceIoDread, fd, dir);
}

EXPORT(int, sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat) {
    TRACY_FUNC(sceIoGetstat, file, stat);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoGetstat, file, stat, Ptr<const _sceIoPathOpt>(block.address()));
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
    return ioctl_guest(emuenv.io, emuenv.mem, fd, cmd, argp.address(), arglen, bufp.address(), buflen, export_name);
}

EXPORT(int, sceIoIoctlAsync) {
    TRACY_FUNC(sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceOff, sceIoLseek, const SceUID fd, const SceOff offset, const SceIoSeekMode whence) {
    TRACY_FUNC(sceIoLseek, fd, offset, whence);
    return seek_file(fd, offset, whence, emuenv.io, export_name);
}

EXPORT(int, sceIoLseekAsync) {
    TRACY_FUNC(sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoMkdir, Ptr<const char> dir, const SceMode mode) {
    TRACY_FUNC(sceIoMkdir, dir, mode);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoMkdir, dir, mode, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoMkdirAsync) {
    TRACY_FUNC(sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode) {
    TRACY_FUNC(sceIoOpen, file, flags, mode);
    // The delay is a wait of the thread, as a slow open would be, instead of a sleep of its host thread
    if (emuenv.cfg.current_config.file_loading_delay > 0) {
        const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
        const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(emuenv.cfg.current_config.file_loading_delay);
        static_cast<void>(thread->delay_until(deadline, false));
    }
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoOpen, file, flags, mode, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoOpenAsync) {
    TRACY_FUNC(sceIoOpenAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, sceIoPread, SceUID fd, Ptr<void> buf, SceSize nbyte, SceOff offset) {
    TRACY_FUNC(sceIoPread, fd, buf, nbyte, offset);
    return pread_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), nbyte, offset, export_name);
}

EXPORT(int, sceIoPreadAsync) {
    TRACY_FUNC(sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize nbyte, SceOff offset) {
    TRACY_FUNC(sceIoPwrite, fd, buf, nbyte, offset);
    return pwrite_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), nbyte, offset, export_name);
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
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoRemove, path, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoRemoveAsync) {
    TRACY_FUNC(sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRename, Ptr<const char> oldname, Ptr<const char> newname) {
    TRACY_FUNC(sceIoRename, oldname, newname);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoRenameOpt));
    return CALL_EXPORT(_sceIoRename, oldname, newname, Ptr<const _sceIoRenameOpt>(block.address()));
}

EXPORT(int, sceIoRenameAsync) {
    TRACY_FUNC(sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoRmdir, Ptr<const char> path) {
    TRACY_FUNC(sceIoRmdir, path);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoRmdir, path, Ptr<const _sceIoPathOpt>(block.address()));
}

EXPORT(int, sceIoRmdirAsync) {
    TRACY_FUNC(sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSync, Ptr<const char> device, const SceUInt32 flag) {
    TRACY_FUNC(sceIoSync, device, flag);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(_sceIoPathOpt));
    return CALL_EXPORT(_sceIoSync, device, flag, Ptr<const _sceIoPathOpt>(block.address()));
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

EXPORT(SceInt32, sceKernelBacktrace, SceUID thread, Ptr<void> frames, SceSize size, Ptr<SceUInt32> count, SceInt32 mode) {
    TRACY_FUNC(sceKernelBacktrace, thread, frames, size, count, mode);
    return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PERMISSION);
}

EXPORT(SceInt32, sceKernelBacktraceSelf, Ptr<void> frames, SceSize size, Ptr<SceUInt32> count, SceUInt32 flags) {
    TRACY_FUNC(sceKernelBacktraceSelf, frames, size, count, flags);
    return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_PERMISSION);
}

EXPORT(int, sceKernelCallModuleExit) {
    TRACY_FUNC(sceKernelCallModuleExit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelCallWithChangeStack, Address base, SceSize size, Address func, int arg) {
    TRACY_FUNC(sceKernelCallWithChangeStack, base, size, func, arg);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    // func runs with sp at the top of the new stack, which is the thread's stack in TLS slots 2 and 3 meanwhile
    const Address top = base + size;
    const uint32_t sp = thread->cpu->get_sp();
    const int old_top = std::exchange(thread->tls_slot(TLS_SP_TOP), static_cast<int>(top));
    const int old_bottom = std::exchange(thread->tls_slot(TLS_SP_BOTTOM), static_cast<int>(base));
    thread->cpu->set_sp(top);
    const std::optional<uint32_t> returned = thread->call_guest(func, { static_cast<uint32_t>(arg), 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF });
    thread->cpu->set_sp(sp);
    thread->tls_slot(TLS_SP_TOP) = old_top;
    thread->tls_slot(TLS_SP_BOTTOM) = old_bottom;
    // A call cut short only comes with the thread's end, which doesn't use the result
    return static_cast<int>(returned.value_or(0));
}

EXPORT(SceInt32, sceKernelCancelEvent, SceUID eventId, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelEvent, eventId, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelEvent, eventId, pNumWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelEventFlag, SceUID event_id, SceUInt pattern, Ptr<SceUInt32> num_wait_thread) {
    TRACY_FUNC(sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
    return CALL_EXPORT(_sceKernelCancelEventFlag, event_id, pattern, num_wait_thread);
}

EXPORT(SceInt32, sceKernelCancelEventWithSetPattern, SceUID eventId, SceUInt32 setPattern, SceUInt64 userData, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelEventWithSetPattern, eventId, setPattern, userData, pNumWaitThreads);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCancelEventWithSetPattern_opt> options = Ptr<SceKernelCancelEventWithSetPattern_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCancelEventWithSetPattern_opt)));
    options.get(emuenv.mem)->userData = userData;
    options.get(emuenv.mem)->pNumWaitThreads = pNumWaitThreads;
    const SceInt32 res = CALL_EXPORT(_sceKernelCancelEventWithSetPattern, eventId, setPattern, options);
    thread->cpu->stack_free(sizeof(SceKernelCancelEventWithSetPattern_opt));
    return res;
}

EXPORT(SceInt32, sceKernelCancelMsgPipe, SceUID msgPipeId, Ptr<SceUInt32> pNumSendWaitThreads, Ptr<SceUInt32> pNumReceiveWaitThreads) {
    TRACY_FUNC(sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
    return CALL_EXPORT(_sceKernelCancelMsgPipe, msgPipeId, pNumSendWaitThreads, pNumReceiveWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelMutex, SceUID mutexId, SceInt32 newCount, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelMutex, mutexId, newCount, pNumWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelRWLock, SceUID rwLockId, Ptr<SceUInt32> pNumReadWaitThreads, Ptr<SceUInt32> pNumWriteWaitThreads, SceInt32 flag) {
    TRACY_FUNC(sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
    return CALL_EXPORT(_sceKernelCancelRWLock, rwLockId, pNumReadWaitThreads, pNumWriteWaitThreads, flag);
}

EXPORT(int, sceKernelCancelSema, SceUID semaId, SceInt32 setCount, Ptr<SceUInt32> pNumWaitThreads) {
    TRACY_FUNC(sceKernelCancelSema, semaId, setCount, pNumWaitThreads);
    return CALL_EXPORT(_sceKernelCancelSema, semaId, setCount, pNumWaitThreads);
}

EXPORT(SceInt32, sceKernelCancelTimer, SceUID timerId, Ptr<SceUInt32> pNumWaitThreads) {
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
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    // The stack bounds are TLS slots 2 and 3, and an sp outside them gives 0
    const int sp = static_cast<int>(thread->cpu->get_sp());
    const int top = thread->tls_slot(TLS_SP_TOP);
    const int bottom = thread->tls_slot(TLS_SP_BOTTOM);
    if (top < sp || sp < bottom)
        return 0;
    return sp - bottom;
}

EXPORT(int, sceKernelCloseModule) {
    TRACY_FUNC(sceKernelCloseModule);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceKernelCreateCond, Ptr<const char> pName, SceUInt32 attr, SceUID mutexId, Ptr<const SceKernelCondOptParam> pOptParam) {
    TRACY_FUNC(sceKernelCreateCond, pName, attr, mutexId, pOptParam);
    return CALL_EXPORT(_sceKernelCreateCond, pName, attr, mutexId, pOptParam);
}

EXPORT(int, sceKernelCreateEventFlag, Ptr<const char> name, unsigned int attr, unsigned int flags, Ptr<const SceKernelEventFlagOptParam> opt) {
    TRACY_FUNC(sceKernelCreateEventFlag, name, attr, flags, opt);
    return CALL_EXPORT(_sceKernelCreateEventFlag, name, attr, flags, opt);
}

EXPORT(int, sceKernelCreateLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<const char> name, SceUInt attr, Ptr<SceKernelLwMutexWork> workarea_mutex, Ptr<SceKernelLwCondOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateLwCond, workarea, name, attr, workarea_mutex, opt_param);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCreateLwCond_opt> options = Ptr<SceKernelCreateLwCond_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateLwCond_opt)));
    options.get(emuenv.mem)->workarea_mutex = workarea_mutex;
    options.get(emuenv.mem)->opt_param = opt_param;
    int res = CALL_EXPORT(_sceKernelCreateLwCond, workarea, name, attr, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateLwCond_opt));
    return res;
}

EXPORT(int, sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelLwMutexOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateLwMutex, workarea, name, attr, init_count, opt_param);
    return CALL_EXPORT(_sceKernelCreateLwMutex, workarea, name, attr, init_count, opt_param);
}

EXPORT(SceUID, sceKernelCreateMsgPipeWithLR, Ptr<const char> name, SceUInt32 type, SceUInt32 attr, SceSize bufSize, Ptr<const SceKernelCreateMsgPipeOpt> opt, Address lr) {
    TRACY_FUNC(sceKernelCreateMsgPipeWithLR, name, type, attr, bufSize, opt, lr);
    // The size, option and return address go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelCreateMsgPipeWithLROpt));
    *Ptr<SceKernelCreateMsgPipeWithLROpt>(block.address()).get(emuenv.mem) = { bufSize, opt, lr, 0 };
    return CALL_EXPORT(_sceKernelCreateMsgPipeWithLR, name, type, attr, Ptr<const SceKernelCreateMsgPipeWithLROpt>(block.address()));
}

EXPORT(SceUID, sceKernelCreateMsgPipe, Ptr<const char> name, SceUInt32 type, SceUInt32 attr, SceSize bufSize, Ptr<const SceKernelCreateMsgPipeOpt> opt) {
    TRACY_FUNC(sceKernelCreateMsgPipe, name, type, attr, bufSize, opt);
    return CALL_EXPORT(sceKernelCreateMsgPipeWithLR, name, type, attr, bufSize, opt, emuenv.kernel.get_thread(thread_id)->cpu->get_lr());
}

EXPORT(int, sceKernelCreateMutex, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateMutex, name, attr, init_count, opt_param);
    return CALL_EXPORT(_sceKernelCreateMutex, name, attr, init_count, opt_param);
}

EXPORT(SceUID, sceKernelCreateRWLock, Ptr<const char> name, SceUInt32 attr, Ptr<const SceKernelMutexOptParam> opt_param) {
    TRACY_FUNC(sceKernelCreateRWLock, name, attr, opt_param);
    return CALL_EXPORT(_sceKernelCreateRWLock, name, attr, opt_param);
}

EXPORT(SceUID, sceKernelCreateSema, Ptr<const char> name, SceUInt attr, int initVal, int maxVal, Ptr<SceKernelSemaOptParam> option) {
    TRACY_FUNC(sceKernelCreateSema, name, attr, initVal, maxVal, option);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCreateSema_opt> options = Ptr<SceKernelCreateSema_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateSema_opt)));
    options.get(emuenv.mem)->maxVal = maxVal;
    options.get(emuenv.mem)->option = option;
    int res = CALL_EXPORT(_sceKernelCreateSema, name, attr, initVal, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateSema_opt));
    return res;
}

EXPORT(int, sceKernelCreateSema_16XX, Ptr<const char> name, SceUInt attr, int initVal, int maxVal, Ptr<SceKernelSemaOptParam> option) {
    TRACY_FUNC(sceKernelCreateSema_16XX, name, attr, initVal, maxVal, option);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    Ptr<SceKernelCreateSema_opt> options = Ptr<SceKernelCreateSema_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateSema_opt)));
    options.get(emuenv.mem)->maxVal = maxVal;
    options.get(emuenv.mem)->option = option;
    int res = CALL_EXPORT(_sceKernelCreateSema_16XX, name, attr, initVal, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateSema_opt));
    return res;
}

EXPORT(SceUID, sceKernelCreateSimpleEvent, Ptr<const char> name, SceUInt32 attr, SceUInt32 init_pattern, Ptr<const SceKernelSimpleEventOptParam> pOptParam) {
    TRACY_FUNC(sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
    return CALL_EXPORT(_sceKernelCreateSimpleEvent, name, attr, init_pattern, pOptParam);
}

EXPORT(SceUID, sceKernelCreateThread, Ptr<const char> name, SceKernelThreadEntry entry, int init_priority, int stack_size, SceUInt attr, int cpu_affinity_mask, Ptr<SceKernelThreadOptParam> option) {
    TRACY_FUNC(sceKernelCreateThread, name, entry, init_priority, stack_size, attr, cpu_affinity_mask, option);
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);

    const auto options = Ptr<SceKernelCreateThread_opt>(thread->cpu->stack_alloc(sizeof(SceKernelCreateThread_opt)));
    *options.get(emuenv.mem) = { .stack_size = stack_size, .attr = attr, .cpu_affinity_mask = cpu_affinity_mask, .option = option };
    SceUID res = CALL_EXPORT(sceKernelCreateThreadForUser, name, entry, init_priority, options);
    thread->cpu->stack_free(sizeof(SceKernelCreateThread_opt));
    return res;
}

EXPORT(SceUID, sceKernelCreateTimer, Ptr<const char> name, SceUInt32 attr, Ptr<const uint32_t> opt_params) {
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
    // Every thread stops at once, the caller too
    emuenv.kernel.request_process_exit(res);
    return SCE_KERNEL_OK;
}

// Puts the size word of an info in a block on the caller's stack, as the user library does for the
// syscall of an info call, 0 without an info. False when the size word can't be read or the block
// can't be written.
template <typename T>
static bool write_info_size_block(const MemState &mem, Ptr<T> info, const GuestStackAlloc &block) {
    SceKernelInfoSizeOpt opt{};
    if (info && !copy_from_guest(mem, &opt.size, info.address(), sizeof(opt.size)))
        return false;
    return copy_to_guest(mem, block.address(), &opt, sizeof(opt));
}

EXPORT(SceInt32, sceKernelGetCallbackInfo, SceUID callbackId, Ptr<SceKernelCallbackInfo> pInfo) {
    TRACY_FUNC(sceKernelGetCallbackInfo, callbackId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetCallbackInfo, callbackId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetCondInfo, SceUID condId, Ptr<SceKernelCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetCondInfo, condId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetCondInfo, condId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetCurrentThreadVfpException) {
    TRACY_FUNC(sceKernelGetCurrentThreadVfpException);
    return emuenv.kernel.get_thread(thread_id)->tls_slot(TLS_VFP_EXCEPTION);
}

EXPORT(SceInt32, sceKernelGetEventFlagInfo, SceUID evfId, Ptr<SceKernelEventFlagInfo> pInfo) {
    TRACY_FUNC(sceKernelGetEventFlagInfo, evfId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetEventFlagInfo, evfId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetEventInfo, SceUID eventId, Ptr<SceKernelEventInfo> pInfo) {
    TRACY_FUNC(sceKernelGetEventInfo, eventId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetEventInfo, eventId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetEventPattern, SceUID event_id, Ptr<SceUInt32> get_pattern) {
    TRACY_FUNC(sceKernelGetEventPattern, event_id, get_pattern);
    return CALL_EXPORT(_sceKernelGetEventPattern, event_id, get_pattern);
}

EXPORT(SceInt32, sceKernelGetLwCondInfo, Ptr<SceKernelLwCondWork> workarea, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetLwCondInfo, workarea, pInfo);
    return CALL_EXPORT(_sceKernelGetLwCondInfo, workarea, pInfo);
}

EXPORT(SceInt32, sceKernelGetLwCondInfoById, SceUID lwCondId, Ptr<SceKernelLwCondInfo> pInfo) {
    TRACY_FUNC(sceKernelGetLwCondInfoById, lwCondId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetLwCondInfoById, lwCondId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetLwMutexInfoById, SceUID lightweight_mutex_id, Ptr<SceKernelLwMutexInfo> info) {
    TRACY_FUNC(sceKernelGetLwMutexInfoById, lightweight_mutex_id, info);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, info, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetLwMutexInfoById, lightweight_mutex_id, info, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetLwMutexInfo, Ptr<SceKernelLwMutexWork> workarea, Ptr<SceKernelLwMutexInfo> info) {
    TRACY_FUNC(sceKernelGetLwMutexInfo, workarea, info);
    return CALL_EXPORT(sceKernelGetLwMutexInfoById, workarea.get(emuenv.mem)->uid, info);
}

EXPORT(int, sceKernelGetModuleInfoByAddr, Ptr<void> addr, Ptr<SceKernelModuleInfo> info) {
    TRACY_FUNC(sceKernelGetModuleInfoByAddr, addr, info);
    const auto mod = emuenv.kernel.find_module_by_addr(addr.address());
    if (mod) {
        // An info the app can't write fails the call like sceKernelGetModuleInfo
        if (!copy_to_guest(emuenv.mem, info.address(), &*mod, sizeof(SceKernelModuleInfo)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return SCE_KERNEL_OK;
    }

    return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NOENT);
}

EXPORT(SceInt32, sceKernelGetMsgPipeInfo, SceUID msgPipeId, Ptr<SceKernelMppInfo> pInfo) {
    TRACY_FUNC(sceKernelGetMsgPipeInfo, msgPipeId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetMsgPipeInfo, msgPipeId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetMutexInfo, SceUID mutexId, Ptr<SceKernelMutexInfo> info) {
    TRACY_FUNC(sceKernelGetMutexInfo, mutexId, info);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, info, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetMutexInfo, mutexId, info, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetOpenPsId) {
    TRACY_FUNC(sceKernelGetOpenPsId);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetPMUSERENR) {
    TRACY_FUNC(sceKernelGetPMUSERENR);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetProcessTime, SceUInt64 *time) {
    TRACY_FUNC(sceKernelGetProcessTime, time);
    if (!time)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    *time = emuenv.kernel.process_time();
    return 0;
}

EXPORT(SceUInt32, sceKernelGetProcessTimeLow) {
    TRACY_FUNC(sceKernelGetProcessTimeLow);
    return static_cast<SceUInt32>(emuenv.kernel.process_time());
}

EXPORT(SceUInt64, sceKernelGetProcessTimeWide) {
    TRACY_FUNC(sceKernelGetProcessTimeWide);
    return emuenv.kernel.process_time();
}

EXPORT(int, sceKernelGetRWLockInfo, SceUID rwlockId, Ptr<SceKernelRWLockInfo> info) {
    TRACY_FUNC(sceKernelGetRWLockInfo, rwlockId, info);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, info, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetRWLockInfo, rwlockId, info, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetSemaInfo, SceUID semaId, Ptr<SceKernelSemaInfo> pInfo) {
    TRACY_FUNC(sceKernelGetSemaInfo, semaId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetSemaInfo, semaId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetSystemInfo, Ptr<SceKernelSystemInfo> pInfo) {
    TRACY_FUNC(sceKernelGetSystemInfo, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetSystemInfo, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(int, sceKernelGetSystemTime, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetSystemTime, time);
    return CALL_EXPORT(_sceKernelGetSystemTime, time);
}

EXPORT(Ptr<Ptr<void>>, sceKernelGetTLSAddr, int key) {
    TRACY_FUNC(sceKernelGetTLSAddr, key);
    return emuenv.kernel.get_thread_tls_addr(emuenv.mem, thread_id, key);
}

// libkernel's sceKernelGetThreadTLSAddr
EXPORT(Ptr<Ptr<void>>, SceLibKernel_35D20E49, SceUID thid, int key) {
    TRACY_FUNC(SceLibKernel_35D20E49, thid, key);
    if (thid == 0 || thid == emuenv.kernel.get_thread(thread_id)->tls_slot(TLS_THREAD_ID))
        thid = thread_id;
    return emuenv.kernel.get_thread_tls_addr(emuenv.mem, thid, key);
}

EXPORT(int, sceKernelGetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    return CALL_EXPORT(_sceKernelGetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
}

EXPORT(SceInt32, sceKernelGetThreadCpuAffinityMask2, SceUID thid) {
    TRACY_FUNC(sceKernelGetThreadCpuAffinityMask2, thid);
    return CALL_EXPORT(_sceKernelGetThreadCpuAffinityMask, thid);
}

EXPORT(SceInt32, sceKernelGetThreadCurrentPriority) {
    TRACY_FUNC(sceKernelGetThreadCurrentPriority);
    return emuenv.kernel.get_thread(thread_id)->tls_slot(TLS_CURRENT_PRIORITY);
}

EXPORT(int, sceKernelGetThreadEventInfo) {
    TRACY_FUNC(sceKernelGetThreadEventInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetThreadExitStatus, SceUID thid, Ptr<SceInt32> pExitStatus) {
    TRACY_FUNC(sceKernelGetThreadExitStatus, thid, pExitStatus);
    return CALL_EXPORT(_sceKernelGetThreadExitStatus, thid, pExitStatus);
}

EXPORT(int, sceKernelGetThreadId) {
    TRACY_FUNC(sceKernelGetThreadId);
    return emuenv.kernel.get_thread(thread_id)->tls_slot(TLS_THREAD_ID);
}

EXPORT(SceInt32, sceKernelGetThreadInfo, SceUID threadId, Ptr<SceKernelThreadInfo> pInfo) {
    TRACY_FUNC(sceKernelGetThreadInfo, threadId, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetThreadInfo, threadId, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetThreadRunStatus, SceKernelThreadRunStatus *status) {
    TRACY_FUNC(sceKernelGetThreadRunStatus, status);
    // The kernel gets the size apart, 0 without a struct
    const SceSize size = status ? status->size : 0;
    return CALL_EXPORT(_sceKernelGetThreadRunStatus, status, &size);
}

EXPORT(SceInt32, sceKernelGetTimerBase, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetTimerBase, timer_handle, time);
    return CALL_EXPORT(_sceKernelGetTimerBase, timer_handle, time);
}

EXPORT(SceInt32, sceKernelGetTimerEventRemainingTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetTimerEventRemainingTime, timer_handle, time);
    return CALL_EXPORT(_sceKernelGetTimerEventRemainingTime, timer_handle, time);
}

EXPORT(SceInt32, sceKernelGetTimerInfo, SceUID timer_handle, Ptr<SceKernelTimerInfo> pInfo) {
    TRACY_FUNC(sceKernelGetTimerInfo, timer_handle, pInfo);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelInfoSizeOpt));
    if (!write_info_size_block(emuenv.mem, pInfo, block))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return CALL_EXPORT(_sceKernelGetTimerInfo, timer_handle, pInfo, Ptr<const SceKernelInfoSizeOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelGetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetTimerTime, timer_handle, time);
    return CALL_EXPORT(_sceKernelGetTimerTime, timer_handle, time);
}

EXPORT(SceUID, sceKernelLoadModule, Ptr<const char> path, int flags, Ptr<const SceKernelLMOption> option) {
    TRACY_FUNC(sceKernelLoadModule, path, flags, option);
    return CALL_EXPORT(_sceKernelLoadModule, path, flags, option);
}

EXPORT(SceUID, sceKernelLoadStartModule, Ptr<const char> moduleFileName, SceSize args, Ptr<const void> argp, SceUInt32 flags, Ptr<const void> pOpt, Ptr<SceInt32> pRes) {
    TRACY_FUNC(sceKernelLoadStartModule, moduleFileName, args, argp, flags, pOpt, pRes);
    // libkernel passes the arguments after argp in a block on the caller's stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelModuleCall_opt));
    *Ptr<SceKernelModuleCall_opt>(block.address()).get(emuenv.mem) = { flags, pOpt, pRes, 0 };
    return CALL_EXPORT(_sceKernelLoadStartModule, moduleFileName, args, argp, Ptr<const SceKernelModuleCall_opt>(block.address()));
}

// Takes a lightweight mutex in its work area for caller, or returns why the user library can't.
static SceInt32 take_lw_mutex(const MemState &mem, Ptr<SceKernelLwMutexWork> workarea, SceUID caller, SceInt32 count) {
    // The atomics need the words aligned
    if (workarea.address() % 4 || !is_valid_addr_len(mem, workarea.address(), sizeof(SceKernelLwMutexWork)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    SceKernelLwMutexWork &work = *workarea.get(mem);
    const SceUInt32 attr = work.attr;
    if (work.uid <= 0)
        return SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID;
    if (count <= 0)
        return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
    SceUInt32 owner = std::atomic_ref(work.owner).load();
    if (owner == 0) {
        if (!(attr & SCE_KERNEL_MUTEX_ATTR_RECURSIVE) && count != 1)
            return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
        if (!std::atomic_ref(work.owner).compare_exchange_strong(owner, static_cast<SceUInt32>(caller)))
            return SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN;
        std::atomic_ref(work.lockCount).store(static_cast<SceUInt32>(count));
        return SCE_KERNEL_OK;
    }
    if (owner != static_cast<SceUInt32>(caller))
        return SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN;
    if (!(attr & SCE_KERNEL_MUTEX_ATTR_RECURSIVE))
        return SCE_KERNEL_ERROR_LW_MUTEX_RECURSIVE;
    // The count wraps past the maximum, and a lock whose true sum isn't above 0 fails
    const SceInt64 sum = static_cast<SceInt64>(static_cast<SceInt32>(std::atomic_ref(work.lockCount).load())) + count;
    if (sum <= 0)
        return SCE_KERNEL_ERROR_LW_MUTEX_LOCK_OVF;
    std::atomic_ref(work.lockCount).store(static_cast<SceUInt32>(sum));
    return SCE_KERNEL_OK;
}

// The registers the user library's lock pushes, which stay on the caller's stack during the syscall
constexpr size_t LW_MUTEX_LOCK_FRAME_SIZE = 16;

// Takes a lightweight mutex in its work area, or locks it with the syscall if that fails.
static SceInt32 lock_lw_mutex(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, Ptr<SceKernelLwMutexWork> workarea, SceInt32 lock_count, Ptr<SceUInt32> ptimeout, bool callbacks) {
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (thread->tls_slot(TLS_LWMUTEX_NO_WAIT) != 0)
        return RET_ERROR(SCE_KERNEL_ERROR_CAN_NOT_WAIT);
    const SceInt32 taken = take_lw_mutex(emuenv.mem, workarea, thread_id, lock_count);
    if (taken >= 0)
        return taken;
    const GuestStackAlloc frame(*thread->cpu, LW_MUTEX_LOCK_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockLwMutex, workarea, lock_count, ptimeout, callbacks);
}

// Frees a lightweight mutex in its work area, or unlocks it with the syscall.
static SceInt32 unlock_lw_mutex(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, Ptr<SceKernelLwMutexWork> workarea, SceInt32 unlock_count) {
    // The atomics need the words aligned
    if (workarea.address() % 8 || !is_valid_addr_len(emuenv.mem, workarea.address(), sizeof(SceKernelLwMutexWork)))
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    SceKernelLwMutexWork &work = *workarea.get(emuenv.mem);
    if (unlock_count <= 0 || work.uid <= 0)
        return CALL_EXPORT(_sceKernelUnlockLwMutex, workarea, unlock_count);
    if (!(work.attr & SCE_KERNEL_MUTEX_ATTR_RECURSIVE) && unlock_count != 1)
        return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
    if (std::atomic_ref(work.owner).load() != static_cast<SceUInt32>(thread_id))
        return SCE_KERNEL_ERROR_LW_MUTEX_NOT_OWNED;
    const SceUInt32 held = std::atomic_ref(work.lockCount).load();
    if (unlock_count > static_cast<SceInt32>(held))
        return SCE_KERNEL_ERROR_LW_MUTEX_UNLOCK_UDF;
    const SceInt32 left = static_cast<SceInt32>(held) - unlock_count;
    std::atomic_ref(work.lockCount).store(static_cast<SceUInt32>(left));
    if (left > 0)
        return SCE_KERNEL_OK;
    // The owner and the wait count are cleared together only while no thread waits
    const std::atomic_ref<std::uint64_t> words = lw_owner_and_waits(work);
    std::uint64_t old = words.load();
    while (true) {
        if (old >> 32) {
            std::atomic_ref(work.lockCount).store(held);
            return CALL_EXPORT(_sceKernelUnlockLwMutex, workarea, unlock_count);
        }
        if (words.compare_exchange_weak(old, 0))
            return SCE_KERNEL_OK;
    }
}

EXPORT(int, sceKernelLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutex, workarea, lock_count, ptimeout);
    return lock_lw_mutex(emuenv, export_name, thread_id, workarea, lock_count, ptimeout, false);
}

EXPORT(int, sceKernelLockLwMutex_0, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutex_0, workarea, lock_count, ptimeout);
    return CALL_EXPORT(sceKernelLockLwMutex, workarea, lock_count, ptimeout);
}

EXPORT(int, sceKernelLockLwMutexCB, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutexCB, workarea, lock_count, ptimeout);
    return lock_lw_mutex(emuenv, export_name, thread_id, workarea, lock_count, ptimeout, true);
}

EXPORT(int, sceKernelLockLwMutexCB_0, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout) {
    TRACY_FUNC(sceKernelLockLwMutexCB_0, workarea, lock_count, ptimeout);
    return CALL_EXPORT(sceKernelLockLwMutexCB, workarea, lock_count, ptimeout);
}

EXPORT(int, sceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockMutex, mutexid, lock_count, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockMutex, mutexid, lock_count, timeout);
}

EXPORT(SceInt32, sceKernelLockMutexCB, SceUID mutexId, SceInt32 lockCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockMutexCB, mutexId, lockCount, pTimeout);
}

EXPORT(SceInt32, sceKernelLockReadRWLock, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockReadRWLock, lock_id, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockReadRWLock, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockReadRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockReadRWLockCB, lock_id, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockReadRWLockCB, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockWriteRWLock, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockWriteRWLock, lock_id, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockWriteRWLock, lock_id, timeout);
}

EXPORT(SceInt32, sceKernelLockWriteRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelLockWriteRWLockCB, lock_id, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelLockWriteRWLockCB, lock_id, timeout);
}

EXPORT(int, sceKernelOpenModule) {
    TRACY_FUNC(sceKernelOpenModule);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelPMonThreadGetCounter) {
    TRACY_FUNC(sceKernelPMonThreadGetCounter);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelPollEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<SceUInt64> user_data) {
    TRACY_FUNC(sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
    return CALL_EXPORT(_sceKernelPollEvent, event_id, bit_pattern, result_pattern, user_data);
}

EXPORT(int, sceKernelPollEventFlag, SceUID event_id, unsigned int flags, unsigned int wait, Ptr<unsigned int> outBits) {
    TRACY_FUNC(sceKernelPollEventFlag, event_id, flags, wait, outBits);
    return CALL_EXPORT(_sceKernelPollEventFlag, event_id, flags, wait, outBits);
}

EXPORT(int, sceKernelPrintBacktrace) {
    TRACY_FUNC(sceKernelPrintBacktrace);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelPulseEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data, SceInt32 notify_arg) {
    TRACY_FUNC(sceKernelPulseEventWithNotifyCallback, event_id, set_pattern, user_data, notify_arg);
    const SceKernelEventNotifyOpt opt{ user_data, notify_arg };
    return CALL_EXPORT(_sceKernelPulseEventWithNotifyCallback, event_id, set_pattern, &opt);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipe, SceUID msgPipeId, Ptr<void> pRecvBuf, SceSize recvSize, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipe, msgPipeId, pRecvBuf, recvSize, waitMode, pResult, pTimeout);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { pRecvBuf, recvSize };
    return CALL_EXPORT(sceKernelReceiveMsgPipeVector, msgPipeId, Ptr<const MsgPipeVector>(piece.address()), 1, waitMode, pResult, pTimeout);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeCB, SceUID msgPipeId, Ptr<void> pRecvBuf, SceSize recvSize, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeCB, msgPipeId, pRecvBuf, recvSize, waitMode, pResult, pTimeout);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { pRecvBuf, recvSize };
    return CALL_EXPORT(sceKernelReceiveMsgPipeVectorCB, msgPipeId, Ptr<const MsgPipeVector>(piece.address()), 1, waitMode, pResult, pTimeout);
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, pTimeout, 0 };
    return CALL_EXPORT(_sceKernelReceiveMsgPipeVector, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelReceiveMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelReceiveMsgPipeVectorCB, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, pTimeout, 0 };
    return CALL_EXPORT(_sceKernelReceiveMsgPipeVectorCB, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(int, sceKernelRegisterThreadEventHandler, Ptr<const char> name, SceUID thread_mask, SceUInt32 mask, Ptr<const void> handler, Address common) {
    TRACY_FUNC(sceKernelRegisterThreadEventHandler, name, thread_mask, mask, handler, common);
    sceKernelRegisterThreadEventHandlerOpt handler_opt = {
        .handler = handler,
        .common = common
    };
    return CALL_EXPORT(_sceKernelRegisterThreadEventHandler, name, thread_mask, mask, &handler_opt);
}

EXPORT(SceInt32, sceKernelSendMsgPipe, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipe, msgPipeId, pSendBuf, sendSize, waitMode, pResult, pTimeout);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { pSendBuf.cast<void>(), sendSize };
    return CALL_EXPORT(sceKernelSendMsgPipeVector, msgPipeId, Ptr<const MsgPipeVector>(piece.address()), 1, waitMode, pResult, pTimeout);
}

EXPORT(SceInt32, sceKernelSendMsgPipeCB, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeCB, msgPipeId, pSendBuf, sendSize, waitMode, pResult, pTimeout);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { pSendBuf.cast<void>(), sendSize };
    return CALL_EXPORT(sceKernelSendMsgPipeVectorCB, msgPipeId, Ptr<const MsgPipeVector>(piece.address()), 1, waitMode, pResult, pTimeout);
}

EXPORT(SceInt32, sceKernelSendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, pTimeout, 0 };
    return CALL_EXPORT(_sceKernelSendMsgPipeVector, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelSendMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelSendMsgPipeVectorCB, msgPipeId, vectors, count, waitMode, pResult, pTimeout);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, pTimeout, 0 };
    return CALL_EXPORT(_sceKernelSendMsgPipeVectorCB, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelSetEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, SceUInt64 user_data, SceInt32 notify_arg) {
    TRACY_FUNC(sceKernelSetEventWithNotifyCallback, event_id, set_pattern, user_data, notify_arg);
    const SceKernelEventNotifyOpt opt{ user_data, notify_arg };
    return CALL_EXPORT(_sceKernelSetEventWithNotifyCallback, event_id, set_pattern, &opt);
}

EXPORT(int, sceKernelSetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo) {
    TRACY_FUNC(sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
    return CALL_EXPORT(_sceKernelSetThreadContextForVM, threadId, pCpuRegisterInfo, pVfpRegisterInfo);
}

EXPORT(SceInt32, sceKernelSetTimerEvent, SceUID timer_handle, SceInt32 type, Ptr<const SceKernelSysClock> interval, SceInt32 repeats) {
    TRACY_FUNC(sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
    return CALL_EXPORT(_sceKernelSetTimerEvent, timer_handle, type, interval, repeats);
}

EXPORT(SceInt32, sceKernelSetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time) {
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
    return CALL_EXPORT(_sceKernelSignalLwCondTo, workarea, thread_target);
}

EXPORT(int, sceKernelStackChkFail) {
    TRACY_FUNC(sceKernelStackChkFail);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, Ptr<const void> pOpt, Ptr<SceInt32> pRes) {
    TRACY_FUNC(sceKernelStartModule, uid, args, argp, flags, pOpt, pRes);
    // libkernel passes the arguments after argp in a block on the caller's stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelModuleCall_opt));
    *Ptr<SceKernelModuleCall_opt>(block.address()).get(emuenv.mem) = { flags, pOpt, pRes, 0 };
    return CALL_EXPORT(_sceKernelStartModule, uid, args, argp, Ptr<const SceKernelModuleCall_opt>(block.address()));
}

EXPORT(int, sceKernelStartThread, SceUID thid, SceSize arglen, const Ptr<void> argp) {
    TRACY_FUNC(sceKernelStartThread, thid, arglen, argp);
    return CALL_EXPORT(_sceKernelStartThread, thid, arglen, argp);
}

EXPORT(int, sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, Ptr<const void> pOpt, Ptr<SceInt32> pRes) {
    TRACY_FUNC(sceKernelStopModule, uid, args, argp, flags, pOpt, pRes);
    // libkernel passes the arguments after argp in a block on the caller's stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelModuleCall_opt));
    *Ptr<SceKernelModuleCall_opt>(block.address()).get(emuenv.mem) = { flags, pOpt, pRes, 0 };
    return CALL_EXPORT(_sceKernelStopModule, uid, args, argp, Ptr<const SceKernelModuleCall_opt>(block.address()));
}

EXPORT(int, sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, SceUInt32 flags, Ptr<const void> pOpt, Ptr<SceInt32> pRes) {
    TRACY_FUNC(sceKernelStopUnloadModule, uid, args, argp, flags, pOpt, pRes);
    // libkernel passes the arguments after argp in a block on the caller's stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelModuleCall_opt));
    *Ptr<SceKernelModuleCall_opt>(block.address()).get(emuenv.mem) = { flags, pOpt, pRes, 0 };
    return CALL_EXPORT(_sceKernelStopUnloadModule, uid, args, argp, Ptr<const SceKernelModuleCall_opt>(block.address()));
}

EXPORT(int, sceKernelTryLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count) {
    TRACY_FUNC(sceKernelTryLockLwMutex, workarea, lock_count);
    return take_lw_mutex(emuenv.mem, workarea, thread_id, lock_count);
}

EXPORT(int, sceKernelTryLockLwMutex_16XX, Ptr<SceKernelLwMutexWork> workarea, int lock_count) {
    TRACY_FUNC(sceKernelTryLockLwMutex_16XX, workarea, lock_count);
    return CALL_EXPORT(sceKernelTryLockLwMutex, workarea, lock_count);
}

EXPORT(int, sceKernelTryReceiveMsgPipe, SceUID msgpipe_id, Ptr<void> recv_buf, SceSize msg_size, SceUInt32 wait_mode, Ptr<SceSize> result) {
    TRACY_FUNC(sceKernelTryReceiveMsgPipe, msgpipe_id, recv_buf, msg_size, wait_mode, result);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { recv_buf, msg_size };
    return CALL_EXPORT(sceKernelTryReceiveMsgPipeVector, msgpipe_id, Ptr<const MsgPipeVector>(piece.address()), 1, wait_mode, result);
}

EXPORT(SceInt32, sceKernelTryReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult) {
    TRACY_FUNC(sceKernelTryReceiveMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, Ptr<SceUInt32>(), 0 };
    return CALL_EXPORT(_sceKernelTryReceiveMsgPipeVector, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(int, sceKernelTrySendMsgPipe, SceUID msgPipeId, Ptr<const void> pSendBuf, SceSize sendSize, SceUInt32 waitMode, Ptr<SceSize> pResult) {
    TRACY_FUNC(sceKernelTrySendMsgPipe, msgPipeId, pSendBuf, sendSize, waitMode, pResult);
    // The one piece goes on the guest stack and the call goes through the vector form
    const GuestStackAlloc piece(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(MsgPipeVector));
    *Ptr<MsgPipeVector>(piece.address()).get(emuenv.mem) = { pSendBuf.cast<void>(), sendSize };
    return CALL_EXPORT(sceKernelTrySendMsgPipeVector, msgPipeId, Ptr<const MsgPipeVector>(piece.address()), 1, waitMode, pResult);
}

EXPORT(SceInt32, sceKernelTrySendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult) {
    TRACY_FUNC(sceKernelTrySendMsgPipeVector, msgPipeId, vectors, count, waitMode, pResult);
    // The mode, result and timeout go to the syscall in a block on the stack
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelMsgPipeVectorOpt));
    *Ptr<SceKernelMsgPipeVectorOpt>(block.address()).get(emuenv.mem) = { waitMode, pResult, Ptr<SceUInt32>(), 0 };
    return CALL_EXPORT(_sceKernelTrySendMsgPipeVector, msgPipeId, vectors, count, Ptr<const SceKernelMsgPipeVectorOpt>(block.address()));
}

EXPORT(int, sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt) {
    TRACY_FUNC(sceKernelUnloadModule, uid, flags, pOpt);
    return CALL_EXPORT(_sceKernelUnloadModule, uid, flags, pOpt);
}

EXPORT(int, sceKernelUnlockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex, workarea, unlock_count);
    return unlock_lw_mutex(emuenv, export_name, thread_id, workarea, unlock_count);
}

EXPORT(int, sceKernelUnlockLwMutex_0, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex_0, workarea, unlock_count);
    return CALL_EXPORT(sceKernelUnlockLwMutex, workarea, unlock_count);
}

EXPORT(int, sceKernelUnlockLwMutex2, Ptr<SceKernelLwMutexWork> workarea, int unlock_count) {
    TRACY_FUNC(sceKernelUnlockLwMutex2, workarea, unlock_count);
    // Arguments the kernel would refuse fail without the syscall, and a misaligned work area is left
    // to the unlock, which refuses it
    if (workarea.address() % 8 == 0 && is_valid_addr_len(emuenv.mem, workarea.address(), sizeof(SceKernelLwMutexWork))) {
        const SceUID uid = workarea.get(emuenv.mem)->uid;
        if (uid < 0)
            return SCE_KERNEL_ERROR_UNKNOWN_LW_MUTEX_ID;
        if (unlock_count <= 0 || uid == 0)
            return SCE_KERNEL_ERROR_ILLEGAL_COUNT;
    }
    return unlock_lw_mutex(emuenv, export_name, thread_id, workarea, unlock_count);
}

EXPORT(SceInt32, sceKernelWaitCond, SceUID condId, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitCond, condId, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitCond, condId, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitCondCB, SceUID condId, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitCondCB, condId, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitCondCB, condId, pTimeout);
}

// The user data and the timeout go to the syscall in a block on the stack, which it reads as 0x10 bytes
EXPORT(SceInt32, sceKernelWaitEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<SceUInt64> user_data, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitEvent, event_id, bit_pattern, result_pattern, user_data, timeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, WAIT_BLOCK_SIZE);
    *Ptr<SceKernelWaitEventOpt>(block.address()).get(emuenv.mem) = { user_data, timeout };
    return CALL_EXPORT(_sceKernelWaitEvent, event_id, bit_pattern, result_pattern, Ptr<const SceKernelWaitEventOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelWaitEventCB, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<SceUInt64> user_data, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, user_data, timeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, WAIT_BLOCK_SIZE);
    *Ptr<SceKernelWaitEventOpt>(block.address()).get(emuenv.mem) = { user_data, timeout };
    return CALL_EXPORT(_sceKernelWaitEventCB, event_id, bit_pattern, result_pattern, Ptr<const SceKernelWaitEventOpt>(block.address()));
}

// The result pattern and the timeout go to the syscall in a block on the stack, read as 0x10 bytes
EXPORT(SceInt32, sceKernelWaitEventFlag, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<SceUInt32> pResultPat, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitEventFlag, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, WAIT_BLOCK_SIZE);
    *Ptr<SceKernelWaitEventFlagOpt>(block.address()).get(emuenv.mem) = { pResultPat, pTimeout };
    return CALL_EXPORT(_sceKernelWaitEventFlag, evfId, bitPattern, waitMode, Ptr<const SceKernelWaitEventFlagOpt>(block.address()));
}

EXPORT(SceInt32, sceKernelWaitEventFlagCB, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<SceUInt32> pResultPat, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, pResultPat, pTimeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, WAIT_BLOCK_SIZE);
    *Ptr<SceKernelWaitEventFlagOpt>(block.address()).get(emuenv.mem) = { pResultPat, pTimeout };
    return CALL_EXPORT(_sceKernelWaitEventFlagCB, evfId, bitPattern, waitMode, Ptr<const SceKernelWaitEventFlagOpt>(block.address()));
}

EXPORT(int, sceKernelWaitException) {
    TRACY_FUNC(sceKernelWaitException);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitExceptionCB) {
    TRACY_FUNC(sceKernelWaitExceptionCB);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelWaitLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitLwCond, workarea, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitLwCond, workarea, timeout);
}

EXPORT(SceInt32, sceKernelWaitLwCondCB, Ptr<SceKernelLwCondWork> pWork, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitLwCondCB, pWork, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitLwCondCB, pWork, pTimeout);
}

// The results and the timeout go to the syscall in a block on the stack
static Ptr<const SceKernelWaitMultipleEventsOpt> wait_multiple_events_block(EmuEnvState &emuenv, const GuestStackAlloc &block, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    *Ptr<SceKernelWaitMultipleEventsOpt>(block.address()).get(emuenv.mem) = { results, timeout, {} };
    return Ptr<const SceKernelWaitMultipleEventsOpt>(block.address());
}

EXPORT(SceInt32, sceKernelWaitMultipleEvents, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitMultipleEvents, events, count, mode, results, timeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelWaitMultipleEventsOpt));
    return CALL_EXPORT(_sceKernelWaitMultipleEvents, events, count, mode, wait_multiple_events_block(emuenv, block, results, timeout));
}

EXPORT(SceInt32, sceKernelWaitMultipleEventsCB, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<SceKernelResultEvent> results, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitMultipleEventsCB, events, count, mode, results, timeout);
    const GuestStackAlloc block(*emuenv.kernel.get_thread(thread_id)->cpu, sizeof(SceKernelWaitMultipleEventsOpt));
    return CALL_EXPORT(_sceKernelWaitMultipleEventsCB, events, count, mode, wait_multiple_events_block(emuenv, block, results, timeout));
}

EXPORT(SceInt32, sceKernelWaitSema, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitSema, semaId, needCount, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitSema, semaId, needCount, pTimeout);
}

EXPORT(SceInt32, sceKernelWaitSemaCB, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout) {
    TRACY_FUNC(sceKernelWaitSemaCB, semaId, needCount, pTimeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitSemaCB, semaId, needCount, pTimeout);
}

EXPORT(int, sceKernelWaitSignal, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitSignal, unknown, delay, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitSignal, unknown, delay, timeout);
}

EXPORT(int, sceKernelWaitSignalCB, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitSignalCB, unknown, delay, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitSignalCB, unknown, delay, timeout);
}

EXPORT(int, sceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEnd, thid, stat, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
    return CALL_EXPORT(_sceKernelWaitThreadEnd, thid, stat, timeout);
}

EXPORT(int, sceKernelWaitThreadEndCB, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout) {
    TRACY_FUNC(sceKernelWaitThreadEndCB, thid, stat, timeout);
    const GuestStackAlloc frame(*emuenv.kernel.get_thread(thread_id)->cpu, FORWARD_FRAME_SIZE);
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

EXPORT(int, sceSblGcAuthMgrAdhocBB224Init) {
    TRACY_FUNC(sceSblGcAuthMgrAdhocBB224Init);
    return UNIMPLEMENTED();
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

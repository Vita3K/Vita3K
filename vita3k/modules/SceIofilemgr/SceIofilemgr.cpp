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

#include "SceIofilemgr.h"

#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/types.h>
#include <mem/functions.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIofilemgr);

// Copies a guest path to copy, or gives the error of one with no terminator in mapped memory or in its first IO_PATH_COPY_MAX bytes
static int check_path(const MemState &mem, Ptr<const char> path, std::string &copy) {
    std::array<char, IO_PATH_COPY_MAX> buffer;
    const int length = strncpy_from_guest(mem, buffer.data(), path.address(), IO_PATH_COPY_MAX);
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (length == IO_PATH_COPY_MAX)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    copy.assign(buffer.data(), length);
    return 0;
}

// Copies a result to the guest up to the first unmapped page, false when it stops or a read only module is in the way
static bool copy_result(EmuEnvState &emuenv, Address dst, const void *src, SceSize size) {
    if (emuenv.kernel.is_read_only_module_range(dst, size))
        return false;
    return copy_to_guest(emuenv.mem, dst, src, size);
}

// Copies the block of a path syscall, which isn't read, false when any of it is unmapped. The block
// is copied before the paths.
template <typename T>
static bool copy_path_block(const MemState &mem, Ptr<const T> opt) {
    T block;
    return copy_from_guest(mem, &block, opt.address(), sizeof(block));
}

static int read_guest_path(const MemState &mem, Ptr<const char> path, std::string &host) {
    // A null path isn't read, the lookup refuses it
    if (!path)
        return 0;
    return check_path(mem, path, host);
}

// An async io request: its event, its parameter block and what it does
struct AsyncIoRequest {
    SceUID uid;
    AsyncIoEventRef event;
    // The 0x18 byte parameter block the app passed, or 0
    Address block;
    // Runs the request on the worker and returns its result
    std::function<SceInt64()> run;
};

// The async io requests of the process, which one host thread runs in the order they came
struct AsyncIoState {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<AsyncIoRequest> queue;
    // The UID of the request the worker runs, or 0
    SceUID running = 0;
    bool stopping = false;
    std::thread worker;

    ~AsyncIoState() {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        if (worker.joinable())
            worker.join();
    }
};

LIBRARY_INIT(SceIofilemgr) {
    emuenv.kernel.obj_store.create<AsyncIoState>();
}

// Gives a request its result. On a PS Vita TV on firmware 3.65 the parameter block gets the result
// in its first two words, keeps its third, gets two words that are neither 0 nor what the app put
// there in the fourth and fifth, an odd kernel UID like value and one like a time, and 0 in the last.
// The event then gets bit 0 with the block's address, or the result without a block. The state's
// lock must be held.
static void finish_async_request(EmuEnvState &emuenv, const AsyncIoRequest &request, SceInt64 result) {
    if (request.block && is_writable_addr_len(emuenv.mem, request.block, 0x18)) {
        auto *const words = Ptr<SceUInt32>(request.block).get(emuenv.mem);
        words[0] = static_cast<SceUInt32>(result);
        words[1] = static_cast<SceUInt32>(static_cast<SceUInt64>(result) >> 32);
        words[3] = static_cast<SceUInt32>(request.uid) & ~0x40000000U;
        words[4] = static_cast<SceUInt32>(emuenv.kernel.process_time()) | 1;
        words[5] = 0;
    }
    request.event->set_system_event(1, request.block ? request.block : static_cast<SceUInt64>(result));
}

static void run_async_requests(EmuEnvState &emuenv, AsyncIoState &state) {
    std::unique_lock<std::mutex> lock(state.mutex);
    while (true) {
        state.wake.wait(lock, [&state] { return state.stopping || !state.queue.empty(); });
        if (state.stopping)
            return;
        AsyncIoRequest request = std::move(state.queue.front());
        state.queue.pop_front();
        state.running = request.uid;
        lock.unlock();
        const SceInt64 result = request.run();
        lock.lock();
        // Under the lock, so a complete sees either the request running or its result set
        finish_async_request(emuenv, request, result);
        state.running = 0;
    }
}

// Queues a request and returns the UID of its event
static SceUID submit_async_request(EmuEnvState &emuenv, Address block, std::function<SceInt64()> run) {
    AsyncIoState &state = *emuenv.kernel.obj_store.get<AsyncIoState>();
    const AsyncIoEventRef event = AsyncIoEventRef::make();
    const SceUID uid = emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.worker.joinable())
            state.worker = std::thread(run_async_requests, std::ref(emuenv), std::ref(state));
        state.queue.push_back({ uid, event, block, std::move(run) });
    }
    state.wake.notify_one();
    return uid;
}

// The checks an async call on a path makes before it queues: a NULL path gives EFAULT and one with
// no device EINVAL
static int check_async_path(EmuEnvState &emuenv, Ptr<const char> path, std::string &host_path) {
    if (!path)
        return SCE_ERROR_ERRNO_EFAULT;
    if (const int error = check_path(emuenv.mem, path, host_path); error < 0)
        return error;
    if (device::get_device(host_path) == VitaIoDevice::_INVALID)
        return SCE_ERROR_ERRNO_EINVAL;
    return 0;
}

SceUID open_file_async(EmuEnvState &emuenv, const char *export_name, Ptr<const char> file, int flags, SceMode mode, Address block) {
    std::string host_file;
    if (const int error = check_async_path(emuenv, file, host_file); error < 0)
        return RET_ERROR(error);
    return submit_async_request(emuenv, block, [&emuenv, export_name, host_file, flags, mode] {
        return static_cast<SceInt64>(open_file(emuenv.io, host_file.c_str(), flags, mode, emuenv.vita_fs_path, export_name));
    });
}

// The path is copied first, then the stat is copied before the lookup
static int chstat(EmuEnvState &emuenv, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits) {
    std::string host_path;
    if (path) {
        if (const int error = check_path(emuenv.mem, path, host_path); error < 0)
            return RET_ERROR(error);
    }
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(emuenv.mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!path)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    return change_stat(emuenv.io, host_path.c_str(), stat ? &stat_copy : nullptr, bits, emuenv.vita_fs_path, export_name);
}

static int chstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits) {
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(emuenv.mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return change_stat_by_fd(emuenv.io, fd, stat ? &stat_copy : nullptr, bits, export_name);
}

EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoChstat, path, stat, bits, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return chstat(emuenv, export_name, path, stat, bits);
}

EXPORT(int, _sceIoChstatAsync) {
    TRACY_FUNC(_sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(_sceIoChstatByFd, fd, stat, bits);
    return chstat_by_fd(emuenv, export_name, fd, stat, bits);
}

EXPORT(int, _sceIoCompleteMultiple) {
    TRACY_FUNC(_sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

// The entry is read into a copy of the guest buffer, which is copied back also when the read fails
static int dread(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoDirent> dir) {
    if (!dir)
        return read_dir(emuenv.io, fd, nullptr, emuenv.vita_fs_path, export_name);
    SceIoDirent entry;
    if (!copy_from_guest(emuenv.mem, &entry, dir.address(), sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int ret = read_dir(emuenv.io, fd, &entry, emuenv.vita_fs_path, export_name);
    if (!copy_result(emuenv, dir.address(), &entry, sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoDevctl, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoDevctl, dev, cmd, indata, opt);
    // The syscall copies 0x18 bytes of the block
    _sceIoControlOpt block;
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x18) || !copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return devctl_guest(emuenv.mem, emuenv.vita_fs_path, dev.address(), cmd, indata.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoDevctlAsync) {
    TRACY_FUNC(_sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoDopen, Ptr<const char> dir, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoDopen, dir, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(emuenv.mem, dir, host_dir); error < 0)
        return RET_ERROR(error);
    return open_dir(emuenv.io, dir ? host_dir.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(_sceIoDread, fd, dir);
    return dread(emuenv, export_name, fd, dir);
}

// The stat is filled in a zeroed copy and copied out after the lookup, also after a failed one
static int getstat(EmuEnvState &emuenv, const char *export_name, Ptr<const char> path, Ptr<SceIoStat> stat) {
    std::string host_path;
    if (path) {
        if (const int error = check_path(emuenv.mem, path, host_path); error < 0)
            return RET_ERROR(error);
    }
    SceIoStat result{};
    const int ret = path ? stat_file(emuenv.io, host_path.c_str(), &result, emuenv.vita_fs_path, export_name) : RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

static int getstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoStat> stat) {
    SceIoStat result{};
    const int ret = stat_file_by_fd(emuenv.io, fd, &result, emuenv.vita_fs_path, export_name);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoGetstat, file, stat, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return getstat(emuenv, export_name, file, stat);
}

EXPORT(int, _sceIoGetstatAsync) {
    TRACY_FUNC(_sceIoGetstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstatByFd, fd, stat);
    return getstat_by_fd(emuenv, export_name, fd, stat);
}

EXPORT(int, _sceIoIoctl, SceUID fd, int cmd, Ptr<const void> argp, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoIoctl, fd, cmd, argp, opt);
    // The syscall copies 0x10 bytes of the block
    _sceIoControlOpt block;
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ioctl_guest(emuenv.io, emuenv.mem, fd, cmd, argp.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoIoctlAsync) {
    TRACY_FUNC(_sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

// The block is copied in and not written back, the offset is the result
EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<const _sceIoLseekOpt> opt) {
    TRACY_FUNC(_sceIoLseek, fd, opt);
    _sceIoLseekOpt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return seek_file(fd, block.offset, block.whence, emuenv.io, export_name);
}

EXPORT(int, _sceIoLseekAsync) {
    TRACY_FUNC(_sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoMkdir, dir, mode, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(emuenv.mem, dir, host_dir); error < 0)
        return RET_ERROR(error);
    return create_dir(emuenv.io, dir ? host_dir.c_str() : nullptr, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoMkdirAsync) {
    TRACY_FUNC(_sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoOpen, file, flags, mode, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_file;
    if (const int error = read_guest_path(emuenv.mem, file, host_file); error < 0)
        return RET_ERROR(error);
    if (file)
        LOG_INFO("Opening file: {}", host_file);
    return open_file(emuenv.io, file ? host_file.c_str() : nullptr, flags, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoOpenAsync) {
    TRACY_FUNC(_sceIoOpenAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPread, SceUID fd, Ptr<void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPread, fd, buf, size, offset);
    // The syscall copies 0x10 bytes of the block
    _sceIoOffsetOpt block;
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, offset.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return pread_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), size, (static_cast<SceOff>(block.high) << 32) | block.low, export_name);
}

EXPORT(int, _sceIoPreadAsync) {
    TRACY_FUNC(_sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPwrite, fd, buf, size, offset);
    // The syscall copies 0x10 bytes of the block
    _sceIoOffsetOpt block;
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, offset.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return pwrite_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), size, (static_cast<SceOff>(block.high) << 32) | block.low, export_name);
}

EXPORT(int, _sceIoPwriteAsync) {
    TRACY_FUNC(_sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRemove, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRemove, path, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(emuenv.mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_file(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRemoveAsync) {
    TRACY_FUNC(_sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name, Ptr<const _sceIoRenameOpt> opt) {
    TRACY_FUNC(_sceIoRename, old_name, new_name, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_old_name;
    if (const int error = read_guest_path(emuenv.mem, old_name, host_old_name); error < 0)
        return RET_ERROR(error);
    std::string host_new_name;
    if (const int error = read_guest_path(emuenv.mem, new_name, host_new_name); error < 0)
        return RET_ERROR(error);
    return rename(emuenv.io, old_name ? host_old_name.c_str() : nullptr, new_name ? host_new_name.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRenameAsync) {
    TRACY_FUNC(_sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRmdir, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRmdir, path, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(emuenv.mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_dir(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRmdirAsync) {
    TRACY_FUNC(_sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

// The flag is for the sync of a mounted device, which the host has nothing for
EXPORT(int, _sceIoSync, Ptr<const char> device, const SceUInt32 flag, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoSync, device, flag, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_device;
    if (const int error = read_guest_path(emuenv.mem, device, host_device); error < 0)
        return RET_ERROR(error);
    return sync_path(emuenv.io, device ? host_device.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoSyncAsync) {
    TRACY_FUNC(_sceIoSyncAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceIoCancel, SceUID uid) {
    TRACY_FUNC(sceIoCancel, uid);
    const Ref<KernelObject> object = emuenv.kernel.objects.find(uid);
    if (!object) {
        // A descriptor is a UID of another class on a PS Vita
        if (is_open_file(emuenv.io, uid) || is_open_dir(emuenv.io, uid))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    }
    if (!object->is<AsyncIoEvent>())
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    AsyncIoState &state = *emuenv.kernel.obj_store.get<AsyncIoState>();
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = std::find_if(state.queue.begin(), state.queue.end(), [uid](const AsyncIoRequest &request) { return request.uid == uid; });
        // A request that runs or ended can't be cancelled
        if (it == state.queue.end())
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        state.queue.erase(it);
    }
    // A cancelled request is gone with its UID
    emuenv.kernel.objects.remove<AsyncIoEvent>(uid, thread_id);
    return 0;
}

EXPORT(int, sceIoChstatByFdAsync) {
    TRACY_FUNC(sceIoChstatByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoClose, const SceUID fd) {
    TRACY_FUNC(sceIoClose, fd);
    return close_file(emuenv.io, fd, export_name);
}

EXPORT(SceUID, sceIoCloseAsync, SceUID fd, Ptr<void> param) {
    TRACY_FUNC(sceIoCloseAsync, fd, param);
    if (!is_open_file(emuenv.io, fd))
        return RET_ERROR(SCE_ERROR_ERRNO_EBADF);
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, fd] {
        return static_cast<SceInt64>(close_file(emuenv.io, fd, export_name));
    });
}

EXPORT(SceInt32, sceIoComplete, SceUID uid) {
    TRACY_FUNC(sceIoComplete, uid);
    const AsyncIoEventRef event = emuenv.kernel.objects.find<AsyncIoEvent>(uid);
    if (!event)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
    AsyncIoState &state = *emuenv.kernel.obj_store.get<AsyncIoState>();
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        const bool queued = std::any_of(state.queue.begin(), state.queue.end(), [uid](const AsyncIoRequest &request) { return request.uid == uid; });
        SceUInt32 pattern = 0;
        // A request still in progress, or whose result wasn't taken, stays
        if (queued || state.running == uid || (event->get_pattern(pattern) == SCE_KERNEL_OK && (pattern & 1)))
            return RET_ERROR(SCE_ERROR_ERRNO_EBUSY);
    }
    emuenv.kernel.objects.remove<AsyncIoEvent>(uid, thread_id);
    return 0;
}

EXPORT(int, sceIoDclose, const SceUID fd) {
    TRACY_FUNC(sceIoDclose, fd);
    return close_dir(emuenv.io, fd, export_name);
}

// A closed descriptor is found when the request runs, unlike the file calls
EXPORT(SceUID, sceIoDcloseAsync, SceUID fd, Ptr<void> param) {
    TRACY_FUNC(sceIoDcloseAsync, fd, param);
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, fd] {
        return static_cast<SceInt64>(close_dir(emuenv.io, fd, export_name));
    });
}

EXPORT(SceUID, sceIoDopenAsync, Ptr<const char> dir, Ptr<void> param) {
    TRACY_FUNC(sceIoDopenAsync, dir, param);
    std::string host_dir;
    if (const int error = check_async_path(emuenv, dir, host_dir); error < 0)
        return RET_ERROR(error);
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, host_dir] {
        return static_cast<SceInt64>(open_dir(emuenv.io, host_dir.c_str(), emuenv.vita_fs_path, export_name));
    });
}

EXPORT(SceUID, sceIoDreadAsync, SceUID fd, Ptr<SceIoDirent> dir, Ptr<void> param) {
    TRACY_FUNC(sceIoDreadAsync, fd, dir, param);
    // The entry is filled in a zeroed copy of the kernel's and copied out whatever the result, so a
    // read of a closed descriptor changes the app's entry too
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, fd, dir] {
        if (!dir)
            return static_cast<SceInt64>(read_dir(emuenv.io, fd, nullptr, emuenv.vita_fs_path, export_name));
        SceIoDirent entry{};
        const int result = read_dir(emuenv.io, fd, &entry, emuenv.vita_fs_path, export_name);
        if (!copy_result(emuenv, dir.address(), &entry, sizeof(entry)))
            return static_cast<SceInt64>(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return static_cast<SceInt64>(result);
    });
}

EXPORT(int, sceIoFlockForSystem) {
    TRACY_FUNC(sceIoFlockForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetPriority) {
    TRACY_FUNC(sceIoGetPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetPriorityForSystem) {
    TRACY_FUNC(sceIoGetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetProcessDefaultPriority) {
    TRACY_FUNC(sceIoGetProcessDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetThreadDefaultPriority) {
    TRACY_FUNC(sceIoGetThreadDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoGetThreadDefaultPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetstatByFdAsync) {
    TRACY_FUNC(sceIoGetstatByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoLseek32, const SceUID fd, const int32_t offset, const SceIoSeekMode whence) {
    TRACY_FUNC(sceIoLseek32, fd, offset, whence);
    return static_cast<int>(seek_file(fd, offset, whence, emuenv.io, export_name));
}

EXPORT(int, sceIoRead, const SceUID fd, Ptr<void> data, const SceSize size) {
    TRACY_FUNC(sceIoRead, fd, data, size);
    return read_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name);
}

EXPORT(SceUID, sceIoReadAsync, SceUID fd, Ptr<void> data, SceSize size, Ptr<void> param) {
    TRACY_FUNC(sceIoReadAsync, fd, data, size, param);
    if (!is_open_file(emuenv.io, fd))
        return RET_ERROR(SCE_ERROR_ERRNO_EBADF);
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, fd, data, size] {
        return static_cast<SceInt64>(read_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name));
    });
}

EXPORT(int, sceIoSetPriority) {
    TRACY_FUNC(sceIoSetPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetPriorityForSystem) {
    TRACY_FUNC(sceIoSetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetProcessDefaultPriority) {
    TRACY_FUNC(sceIoSetProcessDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetThreadDefaultPriority) {
    TRACY_FUNC(sceIoSetThreadDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoSetThreadDefaultPriorityForSystem);
    return UNIMPLEMENTED();
}

// The flag isn't read
EXPORT(int, sceIoSyncByFd, const SceUID fd, const int flag) {
    TRACY_FUNC(sceIoSyncByFd, fd, flag);
    return sync_file(emuenv.io, fd, export_name);
}

EXPORT(int, sceIoSyncByFdAsync) {
    TRACY_FUNC(sceIoSyncByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoWrite, const SceUID fd, Ptr<const void> data, const SceSize size) {
    TRACY_FUNC(sceIoWrite, fd, data, size);
    return write_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name);
}

EXPORT(SceUID, sceIoWriteAsync, SceUID fd, Ptr<const void> data, SceSize size, Ptr<void> param) {
    TRACY_FUNC(sceIoWriteAsync, fd, data, size, param);
    if (!is_open_file(emuenv.io, fd))
        return RET_ERROR(SCE_ERROR_ERRNO_EBADF);
    return submit_async_request(emuenv, param.address(), [&emuenv, export_name, fd, data, size] {
        return static_cast<SceInt64>(write_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name));
    });
}

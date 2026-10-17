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

#include <../SceAppMgr/SceAppMgr.h>
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/device.h>
#include <io/functions.h>
#include <kernel/state.h>
#include <kernel/thread/lightweight.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/guest_printf.h>
#include <modules/module_parent.h>
#include <util/string_utils.h>

#include <io/io.h>

#include <array>
#include <map>
#include <mutex>
#include <string>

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
static bool copy_result(EmuEnvState &emuenv, const MemState &mem, Address dst, const void *src, SceSize size) {
    if (emuenv.kernel.is_read_only_module_range(mem, dst, size))
        return false;
    return copy_to_guest(mem, dst, src, size);
}

// Copies the block of a path syscall, which isn't read, false when any of it is unmapped. The block
// is copied before the paths.
template <typename T>
static bool copy_path_block(const MemState &mem, Ptr<const T> opt) {
    if (!opt)
        return true;
    T block;
    return copy_from_guest(mem, &block, opt.address(), sizeof(block));
}

static int read_guest_path(const MemState &mem, Ptr<const char> path, std::string &host) {
    // A null path isn't read, the lookup refuses it
    if (!path)
        return 0;
    return check_path(mem, path, host);
}

// The path is copied first, then the stat is copied before the lookup
int chstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto &mem = context->thread->cpu->mem;
    std::string host_path;
    if (path) {
        if (const int error = check_path(mem, path, host_path); error < 0)
            return RET_ERROR(error);
    }
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!path)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    return change_stat(*context->io, host_path.c_str(), stat ? &stat_copy : nullptr, bits, emuenv.vita_fs_path, export_name);
}

int chstat_by_fd(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(context->thread->cpu->mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return change_stat_by_fd(*context->io, fd, stat ? &stat_copy : nullptr, bits, export_name);
}

namespace {

constexpr int IO_FLOCK_UNLOCK = 0x110;
constexpr int IO_FLOCK_SHARED = 0x101;
constexpr int IO_FLOCK_EXCLUSIVE = 0x102;
constexpr int IO_FLOCK_RESERVED = 0x104;

using FileLockOwner = std::pair<SceUID, SceUID>;
using FileLockOwners = std::map<FileLockOwner, int>;

std::mutex file_flocks_mutex;
std::map<std::string, FileLockOwners> file_flocks;

void release_file_flock(SceUID process_id, SceUID fd) {
    const std::lock_guard lock(file_flocks_mutex);
    const FileLockOwner owner{ process_id, fd };
    for (auto file = file_flocks.begin(); file != file_flocks.end();) {
        file->second.erase(owner);
        if (file->second.empty())
            file = file_flocks.erase(file);
        else
            ++file;
    }
}

} // namespace

EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoChstat, path, stat, bits, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return chstat(emuenv, thread_id, export_name, path, stat, bits);
}

EXPORT(int, _sceIoChstatAsync) {
    TRACY_FUNC(_sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(_sceIoChstatByFd, fd, stat, bits);
    return chstat_by_fd(emuenv, thread_id, export_name, fd, stat, bits);
}

EXPORT(int, _sceIoCompleteMultiple) {
    TRACY_FUNC(_sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

int devctl(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return devctl_guest(context->thread->cpu->mem, emuenv.vita_fs_path, dev.address(), cmd, indata.address(), inlen, outdata.address(), outlen, export_name);
}

// The ioctl reads its input and output from the guest after the descriptor and command checks
int ioctl(IOState &io, MemState &mem, const char *export_name, SceUID fd, int cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    return ioctl_guest(io, mem, fd, cmd, indata.address(), inlen, outdata.address(), outlen, export_name);
}

static int dread(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, Ptr<SceIoDirent> dir) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto &mem = context->thread->cpu->mem;
    if (!dir)
        return read_dir(*context->io, fd, nullptr, emuenv.vita_fs_path, export_name);
    SceIoDirent entry;
    if (!copy_from_guest(mem, &entry, dir.address(), sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int ret = read_dir(*context->io, fd, &entry, emuenv.vita_fs_path, export_name);
    if (!copy_result(emuenv, mem, dir.address(), &entry, sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoDevctl, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoDevctl, dev, cmd, indata, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<uint8_t, 0x18> block_bytes{};
    if (!opt || !read_guest_memory(context->thread->cpu->mem, opt.address(), block_bytes.data(), block_bytes.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    _sceIoControlOpt block{};
    std::memcpy(&block, block_bytes.data(), sizeof(block));
    return devctl_guest(context->thread->cpu->mem, emuenv.vita_fs_path, dev.address(), cmd, indata.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoDevctlAsync) {
    TRACY_FUNC(_sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoDopen, Ptr<const char> dir, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoDopen, dir, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(context->thread->cpu->mem, dir, host_dir); error < 0)
        return RET_ERROR(error);
    return open_dir(*context->io, dir ? host_dir.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(_sceIoDread, fd, dir);
    return dread(emuenv, thread_id, export_name, fd, dir);
}

// The stat is filled in a zeroed copy and copied out after the lookup, also after a failed one
static int getstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<SceIoStat> stat) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto &mem = context->thread->cpu->mem;
    std::string host_path;
    if (path) {
        if (const int error = check_path(mem, path, host_path); error < 0)
            return RET_ERROR(error);
    }
    const auto normalized_path = string_utils::tolower(host_path);
    const bool is_activation_file = normalized_path == "tm0:/npdrm/act.dat" || normalized_path == "tm0:/psmdrm/act.dat";
    if (is_activation_file)
        LOG_INFO("{}: Checking activation data path '{}'", export_name, host_path);
    SceIoStat result{};
    const int ret = path ? stat_file(*context->io, host_path.c_str(), &result, emuenv.vita_fs_path, export_name) : RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    if (is_activation_file)
        LOG_INFO("{}: Activation data getstat returned {}", export_name, log_hex(ret));
    if (ret == SCE_ERROR_ERRNO_EINVAL && context->io->app_path == "vs0:vsh/shell")
        LOG_WARN("{}: Shell sceIoGetstat('{}') returned {}", export_name, host_path, log_hex(ret));
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, mem, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

static int getstat_by_fd(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, Ptr<SceIoStat> stat) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    SceIoStat result{};
    const int ret = stat_file_by_fd(*context->io, fd, &result, emuenv.vita_fs_path, export_name);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, context->thread->cpu->mem, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoGetstat, file, stat, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return getstat(emuenv, thread_id, export_name, file, stat);
}

EXPORT(int, _sceIoGetstatAsync) {
    TRACY_FUNC(_sceIoGetstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstatByFd, fd, stat);
    return getstat_by_fd(emuenv, thread_id, export_name, fd, stat);
}

EXPORT(int, _sceIoIoctl, SceUID fd, int cmd, Ptr<const void> argp, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoIoctl, fd, cmd, argp, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<uint8_t, 0x10> block_bytes{};
    auto &mem = context->thread->cpu->mem;
    if (!opt || !read_guest_memory(mem, opt.address(), block_bytes.data(), block_bytes.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    _sceIoControlOpt block{};
    std::memcpy(&block, block_bytes.data(), sizeof(block));
    return ioctl_guest(*context->io, mem, fd, cmd, argp.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoIoctlAsync) {
    TRACY_FUNC(_sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

// The block is copied in and not written back, the offset is the result
EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<const _sceIoLseekOpt> opt) {
    TRACY_FUNC(_sceIoLseek, fd, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    _sceIoLseekOpt block;
    if (!copy_from_guest(context->thread->cpu->mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return seek_file(fd, block.offset, block.whence, *context->io, export_name);
}

EXPORT(int, _sceIoLseekAsync) {
    TRACY_FUNC(_sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoMkdir, dir, mode, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(context->thread->cpu->mem, dir, host_dir); error < 0)
        return RET_ERROR(error);
    const int result = create_dir(*context->io, dir ? host_dir.c_str() : nullptr, mode, emuenv.vita_fs_path, export_name);
    if (result == SCE_ERROR_ERRNO_EINVAL && context->io->app_path == "vs0:vsh/shell"
        && (host_dir.starts_with("ux0:bgdl/") || host_dir.starts_with("ux0:/bgdl/")))
        LOG_WARN("Shell BGDL mkdir rejected: path='{}', mode={}, error={}", host_dir, log_hex(mode), log_hex(result));
    return result;
}

EXPORT(int, _sceIoMkdirAsync) {
    TRACY_FUNC(_sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoOpen, file, flags, mode, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_file;
    if (const int error = read_guest_path(context->thread->cpu->mem, file, host_file); error < 0)
        return RET_ERROR(error);
    if (file)
        LOG_TRACE("Opening file: {}", host_file);
    return open_file(*context->io, file ? host_file.c_str() : nullptr, flags, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(SceUID, _sceIoOpenAsync, Ptr<const char> file, const int flags, const SceMode mode, Ptr<uint8_t> result) {
    TRACY_FUNC(_sceIoOpenAsync, file, flags, mode, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return open_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, file, flags, mode, result, emuenv.vita_fs_path, export_name);
}

EXPORT(SceSSize, _sceIoPread, SceUID fd, Ptr<void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPread, fd, buf, size, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<SceUInt32, 4> block{};
    if (!offset || !read_guest_memory(context->thread->cpu->mem, offset.address(), block.data(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceOff position = static_cast<SceOff>((static_cast<uint64_t>(block[1]) << 32) | block[0]);
    return pread_guest_buffer(*context->io, context->thread->cpu->mem, fd, buf.address(), size, position, export_name);
}

EXPORT(int, _sceIoPreadAsync) {
    TRACY_FUNC(_sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPwrite, fd, buf, size, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<SceUInt32, 4> block{};
    if (!offset || !read_guest_memory(context->thread->cpu->mem, offset.address(), block.data(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceOff position = static_cast<SceOff>((static_cast<uint64_t>(block[1]) << 32) | block[0]);
    return pwrite_guest_buffer(*context->io, context->thread->cpu->mem, fd, buf.address(), size, position, export_name);
}

EXPORT(int, _sceIoPwriteAsync) {
    TRACY_FUNC(_sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRemove, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRemove, path, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(context->thread->cpu->mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_file(*context->io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRemoveAsync) {
    TRACY_FUNC(_sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name, Ptr<const _sceIoRenameOpt> opt) {
    TRACY_FUNC(_sceIoRename, old_name, new_name, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_old_name;
    if (const int error = read_guest_path(context->thread->cpu->mem, old_name, host_old_name); error < 0)
        return RET_ERROR(error);
    std::string host_new_name;
    if (const int error = read_guest_path(context->thread->cpu->mem, new_name, host_new_name); error < 0)
        return RET_ERROR(error);
    return rename(*context->io, old_name ? host_old_name.c_str() : nullptr, new_name ? host_new_name.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRenameAsync) {
    TRACY_FUNC(_sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRmdir, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRmdir, path, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(context->thread->cpu->mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_dir(*context->io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRmdirAsync) {
    TRACY_FUNC(_sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

// The flag is for the sync of a mounted device, which the host has nothing for
EXPORT(int, _sceIoSync, Ptr<const char> device, const SceUInt32 flag, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoSync, device, flag, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    if (!copy_path_block(context->thread->cpu->mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_device;
    if (const int error = read_guest_path(context->thread->cpu->mem, device, host_device); error < 0)
        return RET_ERROR(error);
    return sync_path(*context->io, device ? host_device.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoSyncAsync) {
    TRACY_FUNC(_sceIoSyncAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoCancel) {
    TRACY_FUNC(sceIoCancel);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstatByFdAsync) {
    TRACY_FUNC(sceIoChstatByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoClose, const SceUID fd) {
    TRACY_FUNC(sceIoClose, fd);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto identity = emuenv.kernel.get_process_identity(context->thread->cpu->mem);
    const int result = close_file(*context->io, fd, export_name);
    if (result >= 0 && identity)
        release_file_flock(identity->pid, fd);
    return result;
}

EXPORT(int, sceIoCloseAsync) {
    TRACY_FUNC(sceIoCloseAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoComplete, SceUID request_id) {
    TRACY_FUNC(sceIoComplete, request_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return complete_async_io(*context->io, request_id, export_name);
}

EXPORT(int, sceIoDclose, const SceUID fd) {
    TRACY_FUNC(sceIoDclose, fd);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return close_dir(*context->io, fd, export_name);
}

EXPORT(int, sceIoDcloseAsync) {
    TRACY_FUNC(sceIoDcloseAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDopenAsync) {
    TRACY_FUNC(sceIoDopenAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDreadAsync) {
    TRACY_FUNC(sceIoDreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoFlockForSystem, SceUID fd, int operation) {
    TRACY_FUNC(sceIoFlockForSystem, fd, operation);
    if (operation != IO_FLOCK_UNLOCK && operation != IO_FLOCK_SHARED
        && operation != IO_FLOCK_RESERVED && operation != IO_FLOCK_EXCLUSIVE) {
        LOG_ERROR("sceIoFlockForSystem received unsupported operation {}", log_hex(operation));
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto identity = emuenv.kernel.get_process_identity(context->thread->cpu->mem);
    if (!identity) {
        LOG_ERROR("sceIoFlockForSystem could not identify the calling process");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::shared_ptr<FileStats> file;
    {
        const std::lock_guard lock(context->io->fd_mutex);
        const auto it = context->io->std_files.find(fd);
        if (it == context->io->std_files.end())
            return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
        file = it->second;
    }
    std::string path;
    {
        const std::lock_guard lock(file->mutex);
        if (file->closed || !file->is_regular_file())
            return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
        path = file->get_system_location().generic_string();
    }
    if (path.empty()) {
        LOG_ERROR("sceIoFlockForSystem received a file descriptor without a system path");
        return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }

    const FileLockOwner owner{ identity->pid, fd };
    const std::lock_guard lock(file_flocks_mutex);
    auto file_locks = file_flocks.find(path);
    if (operation == IO_FLOCK_UNLOCK) {
        if (file_locks != file_flocks.end()) {
            file_locks->second.erase(owner);
            if (file_locks->second.empty())
                file_flocks.erase(file_locks);
        }
        LOG_TRACE("sceIoFlockForSystem released fd {} for process {}", fd, identity->pid);
        return 0;
    }

    auto &owners = file_flocks[path];
    for (const auto &[other_owner, other_operation] : owners) {
        if (other_owner == owner)
            continue;
        if (operation == IO_FLOCK_EXCLUSIVE
            || other_operation == IO_FLOCK_EXCLUSIVE
            || (operation == IO_FLOCK_RESERVED && other_operation == IO_FLOCK_RESERVED)) {
            LOG_DEBUG("sceIoFlockForSystem operation {} would block for fd {} (held by process {})",
                log_hex(operation), fd, other_owner.first);
            return RET_ERROR(SCE_KERNEL_ERROR_IO_WOULD_BLOCK);
        }
    }
    owners[owner] = operation;
    LOG_TRACE("sceIoFlockForSystem operation {} acquired for fd {} in process {}",
        log_hex(operation), fd, identity->pid);
    return 0;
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
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return static_cast<int>(seek_file(fd, offset, whence, *context->io, export_name));
}

EXPORT(int, sceIoRead, const SceUID fd, Ptr<uint8_t> data, const SceSize size) {
    TRACY_FUNC(sceIoRead, fd, data, size);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return read_guest_buffer(*context->io, context->thread->cpu->mem, fd, data.address(), size, export_name);
}

EXPORT(int, sceIoReadAsync, SceUID fd, Ptr<uint8_t> data, SceSize size, Ptr<uint8_t> result) {
    TRACY_FUNC(sceIoReadAsync, fd, data.address(), size, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return read_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, fd, data, size, result, export_name);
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
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem))
        return UNIMPLEMENTED();
    STUBBED("System I/O thread priorities are not emulated");
    return SCE_KERNEL_OK;
}

EXPORT(int, sceIoSyncByFd, const SceUID fd, const int flag) {
    TRACY_FUNC(sceIoSyncByFd, fd, flag);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return sync_file(*context->io, fd, flag, export_name);
}

EXPORT(int, sceIoSyncByFdAsync) {
    TRACY_FUNC(sceIoSyncByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoWrite, const SceUID fd, Ptr<const uint8_t> data, const SceSize size) {
    TRACY_FUNC(sceIoWrite, fd, data, size);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return write_guest_buffer(*context->io, context->thread->cpu->mem, fd, data.address(), size, export_name);
}

EXPORT(SceUID, sceIoWriteAsync, const SceUID fd, Ptr<const uint8_t> data, const SceSize size, Ptr<uint8_t> result) {
    TRACY_FUNC(sceIoWriteAsync, fd, data.address(), size, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return write_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, fd, data, size, result, export_name);
}

EXPORT(int, SceIofilemgrForDriver_CFAECF18, Ptr<void> callback) {
    TRACY_FUNC(SceIofilemgrForDriver_CFAECF18, callback);
    if (!register_driver_callback(emuenv, thread_id, 0xCFAECF18, callback))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return SCE_KERNEL_OK;
}

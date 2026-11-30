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
#include <kernel/types.h>

#include <array>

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

// Runs a read or a write over a guest buffer one run of host memory at a time. A buffer that isn't
// all mapped goes to the call as null, so the call gives its own error. A short transfer ends it.
template <typename Byte, typename Transfer>
static SceSSize transfer_runs(const MemState &mem, Ptr<Byte> buf, SceSize size, Transfer transfer) {
    if (!is_valid_addr_len(mem, buf.address(), size))
        return transfer(nullptr, size, 0);
    SceSize done = 0;
    do {
        const Address addr = buf.address() + done;
        const SceSize run = host_run_len(mem, addr, size - done);
        const SceSSize result = transfer(Ptr<Byte>(addr).get(mem), run, done);
        if (result < 0)
            return done ? static_cast<SceSSize>(done) : result;
        done += static_cast<SceSize>(result);
        if (static_cast<SceSize>(result) < run)
            break;
    } while (done < size);
    return static_cast<SceSSize>(done);
}

int read_guest_buffer(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<void> buf, SceSize size) {
    return static_cast<int>(transfer_runs(emuenv.mem, buf, size, [&](void *data, SceSize n, SceSize) {
        return static_cast<SceSSize>(read_file(data, emuenv.io, fd, n, export_name));
    }));
}

int write_guest_buffer(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<const void> buf, SceSize size) {
    return static_cast<int>(transfer_runs(emuenv.mem, buf, size, [&](const void *data, SceSize n, SceSize) {
        return static_cast<SceSSize>(write_file(fd, data, n, emuenv.io, export_name));
    }));
}

SceSSize pread_guest_buffer(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<void> buf, SceSize size, SceOff offset) {
    return transfer_runs(emuenv.mem, buf, size, [&](void *data, SceSize n, SceSize done) {
        return pread_file(emuenv.io, fd, data, n, offset + done, export_name);
    });
}

SceSSize pwrite_guest_buffer(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<const void> buf, SceSize size, SceOff offset) {
    return transfer_runs(emuenv.mem, buf, size, [&](const void *data, SceSize n, SceSize done) {
        return pwrite_file(emuenv.io, fd, data, n, offset + done, export_name);
    });
}

int read_guest_path(const MemState &mem, Ptr<const char> path, std::string &host) {
    // A null path isn't read, the lookup refuses it
    if (!path)
        return 0;
    return check_path(mem, path, host);
}

// The path is copied first, then the stat is copied before the lookup
int chstat(EmuEnvState &emuenv, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits) {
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

int chstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits) {
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(emuenv.mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return change_stat_by_fd(emuenv.io, fd, stat ? &stat_copy : nullptr, bits, export_name);
}

EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const void> opt) {
    TRACY_FUNC(_sceIoChstat, path, stat, bits, opt);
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

int devctl(EmuEnvState &emuenv, const char *export_name, const char *dev, SceInt cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    // The device name is copied with a limit of 0x400 bytes
    if (dev && strnlen(dev, 0x400) == 0x400)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    // Commands with these bits are for system programs
    if (cmd & 0xE00)
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    if (indata && !is_valid_addr_len(emuenv.mem, indata.address(), inlen))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!dev)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    // Only the root of a device takes commands
    const VitaIoDevice device = device::get_device(dev);
    if (device == VitaIoDevice::_INVALID || !device::remove_device_from_path(dev, device).empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
    switch (cmd) {
    case SCE_IO_DEVCTL_GET_FREE_SPACE: {
        // The short answer ends before the volume fields
        if (outlen != offsetof(SceIoDevInfo, serial) && outlen != sizeof(SceIoDevInfo))
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

        // A device with no host directory has no volume to report on
        std::error_code error;
        const fs::space_info space = fs::space(emuenv.vita_fs_path / device::get_device_string(device, false), error);
        if (error)
            return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
        // The devices are host directories with no cluster size, so the answer uses a fixed one that
        // the sizes are rounded to
        constexpr SceSize cluster_size = 4096;
        // The answer is built in a buffer filled with 0xFF, which is copied whole
        SceIoDevInfo info;
        std::memset(&info, 0xFF, sizeof(info));
        info.max_size = space.capacity / cluster_size * cluster_size;
        info.free_size = space.available / cluster_size * cluster_size;
        info.cluster_size = cluster_size;
        if (outlen == sizeof(SceIoDevInfo)) {
            info.unused = 0;
            info.serial = 0;
            std::ranges::fill(info.label, ' ');
            info.end = 0;
        }
        if (outdata) {
            if (!is_valid_addr_len(emuenv.mem, outdata.address(), outlen))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
            std::memcpy(outdata.get(emuenv.mem), &info, outlen);
        }
        return 0;
    }
    default:
        // The free space query is the only command a game can use
        LOG_WARN("{}: devctl command {:#x} on {} refused", export_name, cmd, dev);
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    }
}

// The ioctl reads its input and output from the guest after the descriptor and command checks
int ioctl(EmuEnvState &emuenv, const char *export_name, SceUID fd, int cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    if (const int error = ioctl_check(emuenv.io, fd, cmd, export_name); error < 0)
        return error;
    if ((indata && !is_valid_addr_len(emuenv.mem, indata.address(), inlen)) || (outdata && !is_valid_addr_len(emuenv.mem, outdata.address(), outlen)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The buffer cache settings take 0x1C bytes, an input or output shorter than that and not mapped counts as none
    const void *const in = is_valid_addr_len(emuenv.mem, indata.address(), 0x1C) ? indata.get(emuenv.mem) : nullptr;
    void *const out = is_valid_addr_len(emuenv.mem, outdata.address(), 0x1C) ? outdata.get(emuenv.mem) : nullptr;
    return ioctl_file(emuenv.io, fd, cmd, in, out, outlen, export_name);
}

// The entry is read into a copy of the guest buffer, which is copied back also when the read fails
int dread(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoDirent> dir) {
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

EXPORT(int, _sceIoDevctl, const char *dev, SceInt cmd, Ptr<const void> indata, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoDevctl, dev, cmd, indata, opt);
    // The syscall copies 0x18 bytes of the block
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x18))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const _sceIoControlOpt *const block = opt.get(emuenv.mem);
    return devctl(emuenv, export_name, dev, cmd, indata, block->inlen, block->outdata, block->outlen);
}

EXPORT(int, _sceIoDevctlAsync) {
    TRACY_FUNC(_sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoDopen, Ptr<const char> dir) {
    TRACY_FUNC(_sceIoDopen, dir);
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
int getstat(EmuEnvState &emuenv, const char *export_name, Ptr<const char> path, Ptr<SceIoStat> stat) {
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

int getstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoStat> stat) {
    SceIoStat result{};
    const int ret = stat_file_by_fd(emuenv.io, fd, &result, emuenv.vita_fs_path, export_name);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstat, file, stat);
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
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x10))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const _sceIoControlOpt *const block = opt.get(emuenv.mem);
    return ioctl(emuenv, export_name, fd, cmd, argp, block->inlen, block->outdata, block->outlen);
}

EXPORT(int, _sceIoIoctlAsync) {
    TRACY_FUNC(_sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<_sceIoLseekOpt> opt) {
    TRACY_FUNC(_sceIoLseek, fd, opt);
    return seek_file(fd, opt.get(emuenv.mem)->offset, opt.get(emuenv.mem)->whence, emuenv.io, export_name);
}

EXPORT(int, _sceIoLseekAsync) {
    TRACY_FUNC(_sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode) {
    TRACY_FUNC(_sceIoMkdir, dir, mode);
    std::string host_dir;
    if (const int error = read_guest_path(emuenv.mem, dir, host_dir); error < 0)
        return RET_ERROR(error);
    return create_dir(emuenv.io, dir ? host_dir.c_str() : nullptr, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoMkdirAsync) {
    TRACY_FUNC(_sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode) {
    TRACY_FUNC(_sceIoOpen, file, flags, mode);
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
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const _sceIoOffsetOpt *const block = offset.get(emuenv.mem);
    return pread_guest_buffer(emuenv, export_name, fd, buf, size, (static_cast<SceOff>(block->high) << 32) | block->low);
}

EXPORT(int, _sceIoPreadAsync) {
    TRACY_FUNC(_sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPwrite, fd, buf, size, offset);
    // The syscall copies 0x10 bytes of the block
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const _sceIoOffsetOpt *const block = offset.get(emuenv.mem);
    return pwrite_guest_buffer(emuenv, export_name, fd, buf, size, (static_cast<SceOff>(block->high) << 32) | block->low);
}

EXPORT(int, _sceIoPwriteAsync) {
    TRACY_FUNC(_sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRemove, Ptr<const char> path) {
    TRACY_FUNC(_sceIoRemove, path);
    std::string host_path;
    if (const int error = read_guest_path(emuenv.mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_file(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRemoveAsync) {
    TRACY_FUNC(_sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name) {
    TRACY_FUNC(_sceIoRename, old_name, new_name);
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

EXPORT(int, _sceIoRmdir, Ptr<const char> path) {
    TRACY_FUNC(_sceIoRmdir, path);
    std::string host_path;
    if (const int error = read_guest_path(emuenv.mem, path, host_path); error < 0)
        return RET_ERROR(error);
    return remove_dir(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRmdirAsync) {
    TRACY_FUNC(_sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoSync) {
    TRACY_FUNC(_sceIoSync);
    return UNIMPLEMENTED();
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
    return close_file(emuenv.io, fd, export_name);
}

EXPORT(int, sceIoCloseAsync) {
    TRACY_FUNC(sceIoCloseAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoComplete) {
    TRACY_FUNC(sceIoComplete);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDclose, const SceUID fd) {
    TRACY_FUNC(sceIoDclose, fd);
    return close_dir(emuenv.io, fd, export_name);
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
    return read_guest_buffer(emuenv, export_name, fd, data, size);
}

EXPORT(int, sceIoReadAsync) {
    TRACY_FUNC(sceIoReadAsync);
    return UNIMPLEMENTED();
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
    return write_guest_buffer(emuenv, export_name, fd, data, size);
}

EXPORT(int, sceIoWriteAsync) {
    TRACY_FUNC(sceIoWriteAsync);
    return UNIMPLEMENTED();
}

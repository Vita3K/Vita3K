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

#include <io/types.h>
#include <module/module.h>

DECL_EXPORT(int, sceIoClose, SceUID fd);
DECL_EXPORT(int, sceIoRead, SceUID fd, Ptr<uint8_t> data, SceSize size);
DECL_EXPORT(int, sceIoWrite, SceUID fd, Ptr<const uint8_t> data, SceSize size);

typedef struct _sceIoLseekOpt {
    SceOff offset;
    SceIoSeekMode whence;
    uint32_t unk;
} _sceIoLseekOpt;

// A 64 bit file offset as libkernel passes it to the pread and pwrite syscalls, low word first
struct _sceIoOffsetOpt {
    SceUInt32 low;
    SceUInt32 high;
};

// The input length, output buffer and output length of a devctl or ioctl syscall
struct _sceIoControlOpt {
    SceSize inlen;
    Ptr<void> outdata;
    SceSize outlen;
};

// The block libkernel passes to the path syscalls, copied in but not read
struct _sceIoPathOpt {
    SceUInt32 reserved[2];
};

// The block of the rename syscall, which is bigger
struct _sceIoRenameOpt {
    SceUInt32 reserved[4];
};

// The syscalls the libkernel user exports call
DECL_EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits);
DECL_EXPORT(int, _sceIoDopen, Ptr<const char> dir, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir);
DECL_EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat);
DECL_EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoRemove, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name, Ptr<const _sceIoRenameOpt> opt);
DECL_EXPORT(int, _sceIoRmdir, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt);
DECL_EXPORT(int, _sceIoSync, Ptr<const char> device, const SceUInt32 flag, Ptr<const _sceIoPathOpt> opt);
// The devctl and dread behind both the user exports and their syscalls
// The host pointer of a guest buffer of size bytes, or nullptr when it isn't all mapped
template <typename T>
T *mapped_buffer(const MemState &mem, Ptr<T> buf, SceSize size) {
    return is_valid_addr_len(mem, buf.address(), size) ? buf.get(mem) : nullptr;
}

// The chstat calls behind both the user exports and their syscalls, which read the stat first
int chstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits);
int chstat_by_fd(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits);
int devctl(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen);
int ioctl(IOState &io, MemState &mem, const char *export_name, SceUID fd, int cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen);
DECL_EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<const _sceIoLseekOpt> opt);
DECL_EXPORT(int, sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat);
DECL_EXPORT(SceOff, sceIoLseek, SceUID fd, SceOff offset, SceIoSeekMode whence);
DECL_EXPORT(int, sceIoMkdir, Ptr<const char> dir, SceMode mode);
DECL_EXPORT(int, sceIoRemove, Ptr<const char> path);
DECL_EXPORT(int, sceIoRename, Ptr<const char> oldname, Ptr<const char> newname);

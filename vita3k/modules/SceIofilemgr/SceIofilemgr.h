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

// Queues an async open of file and returns the UID of its event, or the error a check found first
SceUID open_file_async(EmuEnvState &emuenv, const char *export_name, Ptr<const char> file, int flags, SceMode mode, Address block);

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

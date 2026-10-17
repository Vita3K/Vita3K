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

DECL_EXPORT(int, _sceIoOpen, Ptr<const char> file, int flags, SceMode mode);
DECL_EXPORT(int, sceIoClose, SceUID fd);
DECL_EXPORT(int, sceIoRead, SceUID fd, Ptr<uint8_t> data, SceSize size);
DECL_EXPORT(int, sceIoWrite, SceUID fd, Ptr<const uint8_t> data, SceSize size);

typedef struct _sceIoLseekOpt {
    SceOff offset;
    SceIoSeekMode whence;
    uint32_t unk;
} _sceIoLseekOpt;

DECL_EXPORT(int, _sceIoDopen, Ptr<const char> dir);
DECL_EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir);
DECL_EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode);
DECL_EXPORT(int, _sceIoSync, Ptr<const char> device, int flag);
DECL_EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<_sceIoLseekOpt> opt);
DECL_EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat);
DECL_EXPORT(int, _sceIoGetstatByFd, SceUID fd, Ptr<SceIoStat> stat);
DECL_EXPORT(int, sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat);
DECL_EXPORT(SceOff, sceIoLseek, SceUID fd, SceOff offset, SceIoSeekMode whence);
DECL_EXPORT(int, sceIoMkdir, Ptr<const char> dir, SceMode mode);
DECL_EXPORT(int, sceIoRemove, Ptr<const char> path);
DECL_EXPORT(int, sceIoRename, Ptr<const char> oldname, Ptr<const char> newname);

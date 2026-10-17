// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#include <module/module.h>

#include "SceIofilemgr.h"

#include <io/io.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <util/tracy.h>

#include "SceIofilemgr.h"
#include "SceIofilemgrForDriver.h"

TRACY_MODULE_NAME(SceIofilemgrForDriver);

EXPORT(int, SceIofilemgrForDriver_sceIoOpen, Ptr<const char> file, int flags, SceMode mode) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoOpen, file, flags, mode);
    return CALL_EXPORT(_sceIoOpen, file, flags, mode, Ptr<const _sceIoPathOpt>{});
}

EXPORT(int, SceIofilemgrForDriver_sceIoRead, SceUID fd, Ptr<uint8_t> data, SceSize size) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoRead, fd, data, size);
    return CALL_EXPORT(sceIoRead, fd, data, size);
}

EXPORT(int, SceIofilemgrForDriver_sceIoWrite, SceUID fd, Ptr<const uint8_t> data, SceSize size) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoWrite, fd, data, size);
    return CALL_EXPORT(sceIoWrite, fd, data, size);
}

EXPORT(int, SceIofilemgrForDriver_sceIoClose, SceUID fd) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoClose, fd);
    return CALL_EXPORT(sceIoClose, fd);
}

EXPORT(SceOff, SceIofilemgrForDriver_sceIoLseek, SceUID fd, SceOff offset, SceIoSeekMode whence) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoLseek, fd, offset, whence);
    return CALL_EXPORT(sceIoLseek, fd, offset, whence);
}

EXPORT(int, SceIofilemgrForDriver_sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoGetstat, file, stat);
    return CALL_EXPORT(sceIoGetstat, file, stat);
}

EXPORT(int, SceIofilemgrForDriver_sceIoMkdir, Ptr<const char> dir, SceMode mode) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoMkdir, dir, mode);
    return CALL_EXPORT(sceIoMkdir, dir, mode);
}

EXPORT(int, SceIofilemgrForDriver_sceIoRemove, Ptr<const char> path) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoRemove, path);
    return CALL_EXPORT(sceIoRemove, path);
}

EXPORT(int, SceIofilemgrForDriver_sceIoRename, Ptr<const char> oldname, Ptr<const char> newname) {
    TRACY_FUNC(SceIofilemgrForDriver_sceIoRename, oldname, newname);
    return CALL_EXPORT(sceIoRename, oldname, newname);
}

EXPORT(SceUID, SceIofilemgrForDriver_ksceIoCreateMountEvent, SceUInt32 mount_point, SceUInt32 events) {
    TRACY_FUNC(SceIofilemgrForDriver_ksceIoCreateMountEvent, mount_point, events);
    constexpr SceUInt32 supported_events = 0x333;
    if (!mount_point || (mount_point & 0xFF) || !events || (events & ~supported_events))
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    if (const SceInt32 error = SimpleEvent::check_create(0, 0, nullptr))
        return RET_ERROR(error);

    const auto event = SimpleEventRef::make(0, "SceIoMountEvent", 0, thread_id, *process_id);
    return emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
}

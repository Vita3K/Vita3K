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

#include <module/module.h>
#include <modules/module_parent.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceSysrootForDriver);

EXPORT(int, sceKernelSysrootIsSafeMode) {
    TRACY_FUNC(sceKernelSysrootIsSafeMode);
    return 0;
}

EXPORT(SceUInt32, SceSysrootForDriver_55392965) {
    TRACY_FUNC(SceSysrootForDriver_55392965);
    return 0;
}

EXPORT(int, SceSysrootForDriver_B0E1FC67) {
    TRACY_FUNC(SceSysrootForDriver_B0E1FC67);
    return 0;
}

EXPORT(void, SceSysrootForDriver_2A5DBD38) {
    TRACY_FUNC(SceSysrootForDriver_2A5DBD38);
    STUBBED("Syscall-frame API type metadata is not modeled");
}

EXPORT(void, SceSysrootForDriver_2BE874EF, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_2BE874EF, callback);
    register_driver_callback(emuenv, thread_id, 0x2BE874EF, callback);
}

EXPORT(void, SceSysrootForDriver_3B19B06B, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_3B19B06B, callback);
    register_driver_callback(emuenv, thread_id, 0x3B19B06B, callback);
}

EXPORT(void, SceSysrootForDriver_70AD47A9, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_70AD47A9, callback);
    register_driver_callback(emuenv, thread_id, 0x70AD47A9, callback);
}

EXPORT(void, SceSysrootForDriver_9A8871F1, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_9A8871F1, callback);
    register_driver_callback(emuenv, thread_id, 0x9A8871F1, callback);
}

EXPORT(void, SceSysrootForDriver_E9B4221F, Ptr<void> callback) {
    TRACY_FUNC(SceSysrootForDriver_E9B4221F, callback);
    register_driver_callback(emuenv, thread_id, 0xE9B4221F, callback);
}

EXPORT(SceUInt32, SceSysrootForDriver_525B24C5) {
    TRACY_FUNC(SceSysrootForDriver_525B24C5);
    return 0;
}

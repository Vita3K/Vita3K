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

#include <camera/camera.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceCameraForDriver);

EXPORT(int, SceCameraForDriver_E81EADE1, SceUID processId) {
    TRACY_FUNC(SceCameraForDriver_E81EADE1, processId);
    return 0;
}

EXPORT(int, SceCameraForDriver_EB1CC2CA, SceUID processId, Ptr<int> devices) {
    TRACY_FUNC(SceCameraForDriver_EB1CC2CA, processId, devices);
    return RET_ERROR(SCE_CAMERA_ERROR_NOT_MOUNTED);
}

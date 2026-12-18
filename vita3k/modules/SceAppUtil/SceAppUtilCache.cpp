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

#include <emuenv/app_util.h>
#include <emuenv/state.h>
#include <io/state.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceAppUtil);

EXPORT(int, sceAppUtilCacheGetDevInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppUtilCacheMount) {
    TRACY_FUNC(sceAppUtilCacheMount);
    // Before sceAppUtilInit, and again after sceAppUtilShutdown, the call is not initialized.
    // On firmware 3.65 the mount is refused with no permission. It creates nothing, so cache0: stays
    // absent and ux0:cache/<title id> is not a directory.
    if (!emuenv.io.app_util_inited)
        return RET_ERROR(SCE_APPUTIL_ERROR_NOT_INITIALIZED);
    return RET_ERROR(SCE_APPUTIL_ERROR_NO_PERMISSION);
}

EXPORT(int, sceAppUtilCacheUmount) {
    TRACY_FUNC(sceAppUtilCacheUmount);
    if (!emuenv.io.app_util_inited)
        return RET_ERROR(SCE_APPUTIL_ERROR_NOT_INITIALIZED);
    if (emuenv.io.device_paths.cache0.empty())
        return RET_ERROR(SCE_APPUTIL_ERROR_NOT_MOUNTED);

    emuenv.io.device_paths.cache0.clear();
    return 0;
}

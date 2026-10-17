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

#include "SceSblAimgr.h"
#include <config/config.h>
#include <io/io.h>
#include <kernel/types.h>
#include <pfsmgr/functions.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>

TRACY_MODULE_NAME(SceSblAIMgrForDriver);

EXPORT(int, SceSblAIMgrForDriver_71608CA3) {
    TRACY_FUNC(SceSblAIMgrForDriver_71608CA3);
    return emuenv.cfg.current_config.pstv_mode ? 1 : 0;
}

EXPORT(uint16_t, SceSblAIMgrForDriver_14345161) {
    TRACY_FUNC(SceSblAIMgrForDriver_14345161);
    const int product_code = console_region_product_code(emuenv.cfg.console_region);
    if (product_code < 0) {
        LOG_ERROR("Invalid configured console region: {}", emuenv.cfg.console_region);
        return std::numeric_limits<uint16_t>::max();
    }
    return static_cast<uint16_t>(product_code);
}

EXPORT(int, _sceKernelGetOpenPsId, uint8_t *id) {
    if (!id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    try {
        const auto open_psid = pfsmgr::get_or_create_open_psid(emuenv.vita_fs_path / "ux0");
        std::copy(open_psid.begin(), open_psid.end(), id);
        return 0;
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot load emulated OpenPSID: {}", error.what());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot load emulated OpenPSID: out of memory");
        return RET_ERROR(SCE_ERROR_ERRNO_ENOMEM);
    }
}

EXPORT(int, sceSblAimgrGetOpenPsId, uint8_t *id) {
    TRACY_FUNC(sceSblAimgrGetOpenPsId, id);
    return CALL_EXPORT(_sceKernelGetOpenPsId, id);
}

EXPORT(int, sceSblAimgrGetConsoleId) {
    TRACY_FUNC(sceSblAimgrGetConsoleId);
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblAIMgrForDriver_274663A0) {
    TRACY_FUNC(SceSblAIMgrForDriver_274663A0);
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblAIMgrForDriver_D78B04A2) {
    TRACY_FUNC(SceSblAIMgrForDriver_D78B04A2);
    // Vita3K currently models a retail (CEX) console.
    return 1;
}

EXPORT(int, SceSblAIMgrForDriver_F4B98F66) {
    TRACY_FUNC(SceSblAIMgrForDriver_F4B98F66);
    return UNIMPLEMENTED();
}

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

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/ptr.h>
#include <regmgr/functions.h>
#include <regmgr/types.h>
#include <util/tracy.h>

#include <array>
#include <string>

TRACY_MODULE_NAME(SceRegMgrService);

static constexpr std::array<const char *, 14> region_names{ {
    "BAS",
    "J1",
    "UC2",
    "AU3",
    "CEK",
    "CEL",
    "KR2",
    "E12",
    "TW1",
    "RU3",
    "MX2",
    "TOL",
    "BR2",
    "CN9",
} };

static const char *get_region_name(SceInt32 region) {
    if (region <= 0 || region >= static_cast<SceInt32>(region_names.size()))
        return nullptr;
    return region_names[region];
}

static SceInt32 get_registry_region(EmuEnvState &emuenv) {
    constexpr char category[] = "/REGISTRY";
    constexpr char name[] = "region_no";

    if (const SceInt32 result = regmgr::get_key_type_error(emuenv.regmgr, category, name, REG_TYPE_INT); result < 0)
        return result;
    const auto info = regmgr::get_value_info(emuenv.regmgr, category, name);
    if (!info)
        return SCE_REGMGR_ERROR_BAD_NAME;
    if (info->size < sizeof(SceInt32))
        return SCE_REGMGR_ERROR_BAD_SIZE;
    std::array<uint8_t, sizeof(SceInt32)> value_bytes{};
    if (!regmgr::get_bin_value(emuenv.regmgr, category, name, value_bytes.data(), value_bytes.size()))
        return SCE_REGMGR_ERROR_BAD_VALUE;

    const SceInt32 region = regmgr::get_int_value(emuenv.regmgr, category, name);
    return get_region_name(region) ? region : SCE_REGMGR_ERROR_BAD_PRODUCT;
}

EXPORT(int, sceRegMgrSrvCnvRegionInt, Ptr<const char> name) {
    TRACY_FUNC(sceRegMgrSrvCnvRegionInt, name);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRegMgrSrvCnvRegionPsCode, SceInt32 region) {
    TRACY_FUNC(sceRegMgrSrvCnvRegionPsCode, region);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRegMgrSrvCnvRegionStr, SceInt32 region, Ptr<char> buf, SceSize size) {
    TRACY_FUNC(sceRegMgrSrvCnvRegionStr, region, buf.address(), size);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRegMgrSrvGetRegion) {
    TRACY_FUNC(sceRegMgrSrvGetRegion);
    const SceInt32 region = get_registry_region(emuenv);
    if (region < 0)
        return RET_ERROR(region);
    return region;
}

EXPORT(int, sceRegMgrSrvGetRegionStr, Ptr<char> buf, SceSize size) {
    TRACY_FUNC(sceRegMgrSrvGetRegionStr, buf.address(), size);
    const SceInt32 region = get_registry_region(emuenv);
    if (region < 0)
        return RET_ERROR(region);
    if (!buf || size < 4)
        return RET_ERROR(SCE_REGMGR_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    const char *region_name = get_region_name(region);
    if (!region_name)
        return RET_ERROR(SCE_REGMGR_ERROR_BAD_PRODUCT);

    if (const SceInt32 result = sce_regmgr::copy_guest_c_string(caller->cpu->mem, buf.address(), std::string(region_name), size); result < 0)
        return RET_ERROR(result);
    return region;
}

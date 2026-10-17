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

#include "SceSblACMgrForKernel.h"
#include "../SceSysmem/SceSysrootForKernel.h"
#include "SceSblACMgr.h"

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <util/tracy.h>

TRACY_MODULE_NAME(SceSblACMgrForKernel);

// Mirrors the ACMgr error codes in Shoui's acmgr_internal.h.
enum SceSblACMgrErrorCode : uint32_t {
    SCE_SBL_ACMGR_ERROR_NOT_FOUND = 0x800F0902,
    SCE_SBL_ACMGR_ERROR_AUTH_INFO = 0x800F0903,
    SCE_SBL_ACMGR_ERROR_ACCESS_DENIED = 0x800F090D,
    SCE_SBL_ACMGR_ERROR_INVALID_PATH = 0x800F090E,
    SCE_SBL_ACMGR_ERROR_INVALID_ARGUMENT = 0x800F0916,
    SCE_SBL_ACMGR_ERROR_NOT_SUPPORTED = 0x800F0925,
    SCE_SBL_ACMGR_ERROR_INVALID_LEVEL = 0x800F0928,
};

EXPORT(int, sceSblACMgrHasCapability, SceUID pid, int bit) {
    TRACY_FUNC(sceSblACMgrHasCapability, pid, bit);
    if (bit < 0 || bit >= 0x100)
        return 0;
    SceSelfAuthInfo auth_info{};
    if (CALL_EXPORT(SceSysrootForKernel_4F0A4066, pid, &auth_info) != SCE_KERNEL_OK)
        return 0;
    return (auth_info.capability.bytes[bit >> 3] >> (~bit & 7)) & 1;
}

EXPORT(int, SceSblACMgrForKernel_6C5AB07F, SceUID pid) {
    TRACY_FUNC(SceSblACMgrForKernel_6C5AB07F, pid);
    return CALL_EXPORT(sceSblACMgrHasCapability, pid, 3);
}

EXPORT(int, SceSblACMgrForKernel_A27E47A7) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_F5AE24AC) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_IsGameProgram, SceUID pid) {
    TRACY_FUNC(SceSblACMgrForKernel_IsGameProgram, pid);
    const auto auth_info = emuenv.kernel.get_process_self_auth_info(pid);
    if (auth_info) {
        const SceUInt64 paid = auth_info->programAuthorityId;
        return (paid & 0xFFF0000000000000ULL) == 0x2100000000000000ULL
            || paid == 0x2F00000000000001ULL;
    }

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return 0;
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity || identity->pid != pid)
        return 0;

    LOG_DEBUG("{}: PID {} has no SELF auth info; using its {} budget to classify game program",
        export_name, pid, identity->budget_name());
    return identity->is_game_budget();
}

EXPORT(int, SceSblACMgrForKernel_5C4BC352) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_AD717E7A) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_3B356B98) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_E79C7A8D) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_1948E9DB) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_SetFSAttributeByAttributeWithMountPoint) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_2AE6CF27) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_30575458) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_IsKernelProgram) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_A67E8E5B) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_FF7125DE) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_4DB7F512) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_AE1AF154) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_FD00C72A) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_84604EED) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_4CBD6156) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_456DA7AC) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_8A54DF3A) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_426A4E8C) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_A92CD636) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_6D8A88B7) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_BE5667C5) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_GetPaid, SceUID pid, Ptr<SceUInt64> paid) {
    TRACY_FUNC(SceSblACMgrForKernel_GetPaid, pid, paid.address());
    if (!paid)
        return RET_ERROR(SCE_SBL_ACMGR_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }

    SceSelfAuthInfo auth_info{};
    if (CALL_EXPORT(SceSysrootForKernel_4F0A4066, pid, &auth_info) != SCE_KERNEL_OK)
        return RET_ERROR(SCE_SBL_ACMGR_ERROR_INVALID_ARGUMENT);

    if (!write_guest_memory(caller->cpu->mem, paid.address(), &auth_info.programAuthorityId, sizeof(auth_info.programAuthorityId)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return SCE_KERNEL_OK;
}

EXPORT(int, SceSblACMgrForKernel_5F9AF49C) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_8241AB5C) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_IsSystemProgram) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_2A29453C) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_091F7247) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_962CD237) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_B836CF13) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_0139FC20) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_D0E11C89) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_E87D1777) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_C98D82EE) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_B12CEAA8) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_GetMediaType) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_062CAEB2) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_0924896F) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_0B6E6CD7) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_991FDC15) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_D7AD8471) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblACMgrForKernel_FBA1A256) {
    return UNIMPLEMENTED();
}

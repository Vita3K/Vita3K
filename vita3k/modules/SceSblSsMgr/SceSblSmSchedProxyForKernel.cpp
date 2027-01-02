// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "SceSblSmSchedProxyForKernel.h"
#include <util/tracy.h>

#include <cstdint>

TRACY_MODULE_NAME(SceSblSmSchedProxyForKernel);

namespace {
enum SceSblSmSchedError : uint32_t {
    SCE_SBL_ERROR_SMSCHED_NO_MEMORY = 0x800F040Cu,
    SCE_SBL_ERROR_SMSCHED_INVALID_ARGUMENT = 0x800F0416u,
    SCE_SBL_ERROR_SMSCHED_NOT_SUPPORTED = 0x800F0425u,
    SCE_SBL_ERROR_SMSCHED_NOT_READY = 0x800F0426u,
    SCE_SBL_ERROR_SMSCHED_SK_START = 0x800F0427u,
    SCE_SBL_ERROR_SMSCHED_ILLEGAL_STATE = 0x800F0429u,
    SCE_SBL_ERROR_SMSCHED_NO_REQUEST = 0x800F042Bu,
    SCE_SBL_ERROR_SMSCHED_BUSY = 0x800F042Eu,
};
}

EXPORT(SceInt32, ksceSblSmSchedProxyInvoke,
    SceUInt32 arg0, SceUInt32 arg1, SceUInt32 arg2,
    Ptr<const SceUInt32> input, Ptr<const void> auth, Ptr<SceUID> session_id) {
    TRACY_FUNC(ksceSblSmSchedProxyInvoke, arg0, arg1, arg2, input, auth, session_id);
    LOG_WARN_ONCE("{} called but the secure-monitor scheduler is not emulated", export_name);
    return static_cast<SceInt32>(SCE_SBL_ERROR_SMSCHED_NOT_READY);
}

EXPORT(SceInt32, ksceSblSmSchedProxyEnableCry2ArmInterrupt,
    SceUID session_id, SceInt32 channel, Ptr<const void> handler, Ptr<void> arg) {
    TRACY_FUNC(ksceSblSmSchedProxyEnableCry2ArmInterrupt, session_id, channel, handler, arg);
    LOG_WARN_ONCE("{} called but the secure-monitor scheduler is not emulated", export_name);
    return static_cast<SceInt32>(SCE_SBL_ERROR_SMSCHED_NOT_READY);
}

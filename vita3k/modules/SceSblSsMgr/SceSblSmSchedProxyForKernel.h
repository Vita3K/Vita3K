// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <module/module.h>

DECL_EXPORT(SceInt32, ksceSblSmSchedProxyInvoke,
    SceUInt32 arg0, SceUInt32 arg1, SceUInt32 arg2,
    Ptr<const SceUInt32> input, Ptr<const void> auth, Ptr<SceUID> session_id);
DECL_EXPORT(SceInt32, ksceSblSmSchedProxyEnableCry2ArmInterrupt,
    SceUID session_id, SceInt32 channel, Ptr<const void> handler, Ptr<void> arg);
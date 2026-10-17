#pragma once

#include <kernel/types.h>
#include <module/module.h>
#include <util/self_auth_info.h>

DECL_EXPORT(int, SceSysrootForKernel_4F0A4066, SceUID process_id, SceSelfAuthInfo *info);
DECL_EXPORT(int, SceSysrootForKernel_1247A825, SceUID process_id, SceUInt32 state);
DECL_EXPORT(int, SceSysrootForKernel_733C243E, Ptr<const void> processmgr_ops);
DECL_EXPORT(int, SceSysrootForKernel_D29BCA77, Ptr<const void> runtime_ops);
DECL_EXPORT(Ptr<const void>, sceKernelSysrootGetKblParam);
DECL_EXPORT(Ptr<void>, sceKernelSysrootGetSharedMemory);
DECL_EXPORT(int, sceKernelSysrootProcessmgrStart2);
DECL_EXPORT(void, sceKernelSysrootSetModulePrivate, SceUInt32 index, Ptr<void> data);

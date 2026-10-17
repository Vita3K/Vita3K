#pragma once

#include <kernel/types.h>
#include <module/module.h>

DECL_EXPORT(SceUInt32, SceSysrootForDriver_8AA268D6, SceUInt32 capability);
DECL_EXPORT(void, SceSysrootForDriver_6E0BC27C);
DECL_EXPORT(int, SceSysrootForDriver_A43599E9);
DECL_EXPORT(void, sceKernelSysrootDisableAutoClockDown);
DECL_EXPORT(void, sceKernelSysrootEnableAutoClockDown);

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

#pragma once

#include <module/module.h>

struct MsgPipeVector;
struct SceKernelModuleInfo;

DECL_EXPORT(int, sceKernelGetModuleInfoByAddr, Ptr<void> addr, Ptr<SceKernelModuleInfo> info);
DECL_EXPORT(int, sceClibPrintf, Ptr<const char> fmt, module::vargs args);
DECL_EXPORT(int, sceKernelGetRandomNumber, Ptr<void> output, unsigned int size);
DECL_EXPORT(SceInt64, __sce_aeabi_ldiv0, SceInt64 return_value);
DECL_EXPORT(SceInt32, sceKernelReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, sceKernelReceiveMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, sceKernelSendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, sceKernelSendMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, sceKernelTryReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult);
DECL_EXPORT(SceInt32, sceKernelTrySendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, SceUInt32 waitMode, Ptr<SceSize> pResult);

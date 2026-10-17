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

#include <kernel/types.h>

DECL_EXPORT(int, sceKernelGetProcessId);
DECL_EXPORT(int, sceKernelThreadMgrProcessCreate, Ptr<void> process);
DECL_EXPORT(SceInt32, sceKernelGetCallbackCount, SceUID callbackId);
DECL_EXPORT(SceInt32, _sceKernelGetSystemTime, Ptr<SceKernelSysClock> time);
DECL_EXPORT(uint64_t, sceKernelGetSystemTimeWide);
DECL_EXPORT(SceInt32, ksceKernelRegisterCallbackToEvent, SceUID eventId, SceUID callbackId, SceUInt32 notifyId);
DECL_EXPORT(SceInt32, ksceKernelUnregisterCallbackFromEvent, SceUID eventId, SceUID callbackId);
DECL_EXPORT(SceInt32, ksceKernelUnregisterCallbackFromEventAll, SceUID eventId);
DECL_EXPORT(SceInt32, sceKernelClearEvent, SceUID event_id, SceUInt32 clear_pattern);
DECL_EXPORT(SceInt32, sceKernelClearEventFlag, SceUID evfId, SceUInt32 bitPattern);
DECL_EXPORT(SceInt32, ksceKernelInitializeFastMutex, Ptr<void> work_area_ptr, Ptr<const char> name_ptr, SceUInt32 attr, Ptr<void> opt_ptr);
DECL_EXPORT(int, ksceKernelCreateMutex, Ptr<const char> name_ptr, SceUInt attr, int init_count, Ptr<const SceKernelMutexOptParam> opt_param);

struct sceKernelRegisterThreadEventHandlerOpt {
    Ptr<const void> handler;
    Address common;
    int reserved0;
    int reserved1;
};

// The result list and the timeout, packed in a 0x10 byte block by the user wrappers of
// sceKernelWaitMultipleEvents, which the syscall copies whole
struct SceKernelWaitMultipleEventsOpt {
    Ptr<SceKernelResultEvent> results;
    Ptr<SceUInt32> timeout;
    // Not read
    SceUInt32 reserved[2];
};
static_assert(sizeof(SceKernelWaitMultipleEventsOpt) == 0x10, "Incorrect size");

// The result pattern and timeout pointers, packed in a struct by the user wrappers of
// sceKernelWaitEventFlag and sceKernelWaitEventFlagCB
struct SceKernelWaitEventFlagOpt {
    Ptr<SceUInt32> result_pattern;
    Ptr<SceUInt32> timeout;
};

// The user data and timeout pointers, packed in a struct by the user wrappers of sceKernelWaitEvent
// and sceKernelWaitEventCB
struct SceKernelWaitEventOpt {
    Ptr<SceUInt64> user_data;
    Ptr<SceUInt32> timeout;
};

// The user data and the notify argument, packed in a struct by the user wrappers of
// sceKernelSetEventWithNotifyCallback and sceKernelPulseEventWithNotifyCallback
struct SceKernelEventNotifyOpt {
    SceUInt64 user_data;
    SceInt32 notify_arg;
};

struct MsgPipeVector;

// The mode, result and timeout of a message pipe send or receive, packed in a struct by the user
// wrappers of the vector calls. The try calls leave the timeout unused.
struct SceKernelMsgPipeVectorOpt {
    SceUInt32 mode;
    Ptr<SceSize> result;
    Ptr<SceUInt32> timeout;
    SceUInt32 reserved;
};

// The buffer size, option and caller of a message pipe create, packed in a struct by the user wrapper
struct SceKernelCreateMsgPipeWithLROpt {
    SceSize size;
    Ptr<const SceKernelCreateMsgPipeOpt> opt;
    Address lr;
    SceUInt32 reserved;
};

// The size of the info to copy, packed in a struct by the user wrappers of the info calls
struct SceKernelInfoSizeOpt {
    SceSize size;
    SceUInt32 reserved;
};

DECL_EXPORT(SceInt32, _sceKernelWaitEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<const SceKernelWaitEventOpt> opt);
DECL_EXPORT(SceInt32, _sceKernelWaitEventCB, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<const SceKernelWaitEventOpt> opt);
DECL_EXPORT(SceInt32, _sceKernelWaitEventFlag, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<const SceKernelWaitEventFlagOpt> opt);
DECL_EXPORT(SceInt32, _sceKernelWaitEventFlagCB, SceUID evfId, SceUInt32 bitPattern, SceUInt32 waitMode, Ptr<const SceKernelWaitEventFlagOpt> opt);
// The waits behind both the user exports and their syscalls
SceInt32 wait_event(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID event_id, SceUInt32 bit_pattern, SceUInt32 *result_pattern, SceUInt64 *user_data, SceUInt32 *timeout, bool callbacks);
SceInt32 wait_event_flag(EmuEnvState &emuenv, const char *export_name, SceUID thread_id, SceUID evf_id, SceUInt32 bit_pattern, SceUInt32 wait_mode, SceUInt32 *out_bits, SceUInt32 *timeout, bool callbacks);
namespace threadmgr {
SceInt32 register_thread_event_handler(EmuEnvState &emuenv, SceUID thread_id, SceUID thread_mask, SceUInt32 mask, Ptr<const void> handler, Address common);
}

DECL_EXPORT(SceInt32, _sceKernelWaitMultipleEvents, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<const SceKernelWaitMultipleEventsOpt> opt);
DECL_EXPORT(SceInt32, _sceKernelWaitMultipleEventsCB, Ptr<const SceKernelWaitEvent> events, SceUInt32 count, SceUInt32 mode, Ptr<const SceKernelWaitMultipleEventsOpt> opt);

DECL_EXPORT(SceInt32, _sceKernelSetEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, const SceKernelEventNotifyOpt *opt);
DECL_EXPORT(SceInt32, _sceKernelPulseEventWithNotifyCallback, SceUID event_id, SceUInt32 set_pattern, const SceKernelEventNotifyOpt *opt);
DECL_EXPORT(SceUID, _sceKernelCreateCond, Ptr<const char> pName, SceUInt32 attr, SceUID mutexId, Ptr<const SceKernelCondOptParam> pOptParam);
DECL_EXPORT(SceInt32, _sceKernelGetCondInfo, SceUID condId, Ptr<SceKernelCondInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(int, _sceKernelGetThreadExitStatus, SceUID thid, Ptr<SceInt32> pExitStatus);
DECL_EXPORT(SceInt32, _sceKernelGetSystemInfo, Ptr<SceKernelSystemInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(int, _sceKernelGetSystemTime, Ptr<SceKernelSysClock> time);
DECL_EXPORT(SceInt32, _sceKernelGetMsgPipeInfo, SceUID msgPipeId, Ptr<SceKernelMppInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(int, _sceKernelSignalLwCond, Ptr<SceKernelLwCondWork> workarea);
DECL_EXPORT(int, _sceKernelSignalLwCondAll, Ptr<SceKernelLwCondWork> workarea);
DECL_EXPORT(SceInt32, _sceKernelSignalLwCondTo, Ptr<SceKernelLwCondWork> workarea, SceUID thread_target);
DECL_EXPORT(SceUID, _sceKernelCreateSimpleEvent, Ptr<const char> name, SceUInt32 attr, SceUInt32 init_pattern, Ptr<const SceKernelSimpleEventOptParam> pOptParam);
DECL_EXPORT(int, _sceKernelCreateTimer, Ptr<const char> name, SceUInt32 attr, Ptr<const uint32_t> opt_params);
DECL_EXPORT(int, _sceKernelPollEvent, SceUID event_id, SceUInt32 bit_pattern, Ptr<SceUInt32> result_pattern, Ptr<SceUInt64> user_data);
DECL_EXPORT(int, __sceKernelCreateLwMutex, Ptr<SceKernelLwMutexWork> workarea, Ptr<const char> name, unsigned int attr, Ptr<SceKernelCreateLwMutex_opt> opt);
DECL_EXPORT(int, _sceKernelDeleteLwMutex, Ptr<SceKernelLwMutexWork> workarea);
DECL_EXPORT(int, _sceKernelLockLwMutex, Ptr<SceKernelLwMutexWork> workarea, int lock_count, Ptr<SceUInt32> ptimeout, SceInt32 callbacks);
DECL_EXPORT(SceInt32, _sceKernelUnlockLwMutex, Ptr<SceKernelLwMutexWork> workarea, SceInt32 unlock_count);
DECL_EXPORT(int, _sceKernelDeleteLwCond, Ptr<SceKernelLwCondWork> workarea);
DECL_EXPORT(int, _sceKernelGetLwMutexInfoById, SceUID lightweight_mutex_id, Ptr<SceKernelLwMutexInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceUID, _sceKernelCreateRWLock, Ptr<const char> name, SceUInt32 attr, Ptr<const SceKernelMutexOptParam> opt_param);
DECL_EXPORT(int, _sceKernelCreateMutex, Ptr<const char> name, SceUInt attr, int init_count, Ptr<SceKernelMutexOptParam> opt_param);
DECL_EXPORT(int, sceKernelDeleteMutex, SceUID mutexid);
DECL_EXPORT(SceInt32, _sceKernelLockMutexCB, SceUID mutexId, SceInt32 lockCount, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, _sceKernelLockReadRWLock, SceUID lock_id, Ptr<SceUInt32> timeout);
DECL_EXPORT(SceInt32, _sceKernelLockReadRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout);
DECL_EXPORT(SceInt32, _sceKernelLockWriteRWLock, SceUID lock_id, Ptr<SceUInt32> timeout);
DECL_EXPORT(SceInt32, _sceKernelLockWriteRWLockCB, SceUID lock_id, Ptr<SceUInt32> timeout);
DECL_EXPORT(int, _sceKernelCreateLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<const char> name, SceUInt attr, Ptr<SceKernelCreateLwCond_opt> opt);
DECL_EXPORT(SceInt32, _sceKernelGetLwCondInfo, Ptr<SceKernelLwCondWork> workarea, Ptr<SceKernelLwCondInfo> pInfo);
DECL_EXPORT(SceInt32, _sceKernelGetLwCondInfoById, SceUID lwCondId, Ptr<SceKernelLwCondInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetCallbackInfo, SceUID callbackId, Ptr<SceKernelCallbackInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(int, _sceKernelGetRWLockInfo, SceUID rwlockId, Ptr<SceKernelRWLockInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetThreadCpuAffinityMask, SceUID thid);
DECL_EXPORT(int, _sceKernelWaitLwCond, Ptr<SceKernelLwCondWork> workarea, Ptr<SceUInt32> timeout);
DECL_EXPORT(SceInt32, _sceKernelWaitLwCondCB, Ptr<SceKernelLwCondWork> pWork, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(int, sceKernelCreateThreadForUser, Ptr<const char> name, SceKernelThreadEntry entry, int init_priority, Ptr<const SceKernelCreateThread_opt> args);
DECL_EXPORT(int, _sceKernelStartThread, SceUID thid, SceSize arglen, Ptr<void> argp);
DECL_EXPORT(SceInt32, _sceKernelGetThreadInfo, SceUID threadId, Ptr<SceKernelThreadInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetThreadRunStatus, SceKernelThreadRunStatus *status, const SceSize *size);
DECL_EXPORT(SceInt32, sceKernelGetThreadmgrUIDClass, SceUID uid);
DECL_EXPORT(int, _sceKernelLockMutex, SceUID mutexid, int lock_count, Ptr<SceUInt32> timeout);
DECL_EXPORT(SceUID, _sceKernelCreateEventFlag, Ptr<const char> pName, SceUInt32 attr, SceUInt32 initPattern, Ptr<const SceKernelEventFlagOptParam> pOptParam);
DECL_EXPORT(int, _sceKernelCreateSema, Ptr<const char> name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt);
DECL_EXPORT(int, _sceKernelCreateSema_16XX, Ptr<const char> name, SceUInt attr, int initVal, Ptr<SceKernelCreateSema_opt> opt);
DECL_EXPORT(int, _sceKernelGetMutexInfo, SceUID mutexId, Ptr<SceKernelMutexInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetSemaInfo, SceUID semaId, Ptr<SceKernelSemaInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelWaitCond, SceUID condId, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, _sceKernelWaitCondCB, SceUID condId, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, _sceKernelGetTimerBase, SceUID timer_handle, Ptr<SceKernelSysClock> time);
DECL_EXPORT(SceInt32, _sceKernelGetTimerEventRemainingTime, SceUID timer_handle, Ptr<SceKernelSysClock> time);
DECL_EXPORT(SceInt32, _sceKernelGetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time);
DECL_EXPORT(SceInt32, _sceKernelGetTimerInfo, SceUID timer_handle, Ptr<SceKernelTimerInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelSetTimerEvent, SceUID timer_handle, SceInt32 type, Ptr<const SceKernelSysClock> interval, SceInt32 repeats);
DECL_EXPORT(SceInt32, _sceKernelSetTimerTime, SceUID timer_handle, Ptr<SceKernelSysClock> time);
DECL_EXPORT(SceInt32, _sceKernelWaitSema, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, _sceKernelWaitSemaCB, SceUID semaId, SceInt32 needCount, Ptr<SceUInt32> pTimeout);
DECL_EXPORT(SceInt32, _sceKernelGetEventFlagInfo, SceUID evfId, Ptr<SceKernelEventFlagInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetEventInfo, SceUID eventId, Ptr<SceKernelEventInfo> pInfo, Ptr<const SceKernelInfoSizeOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelGetEventPattern, SceUID event_id, Ptr<SceUInt32> get_pattern);
DECL_EXPORT(int, _sceKernelPollEventFlag, SceUID event_id, unsigned int flags, unsigned int wait, Ptr<unsigned int> outBits);
DECL_EXPORT(SceInt32, _sceKernelCancelEventFlag, SceUID event_id, SceUInt pattern, Ptr<SceUInt32> num_wait_thread);
DECL_EXPORT(int, _sceKernelCancelSema, SceUID semaId, SceInt32 setCount, Ptr<SceUInt32> pNumWaitThreads);
DECL_EXPORT(SceInt32, _sceKernelCancelEvent, SceUID eventId, Ptr<SceUInt32> pNumWaitThreads);
DECL_EXPORT(SceInt32, _sceKernelCancelEventWithSetPattern, SceUID eventId, SceUInt32 setPattern, Ptr<SceKernelCancelEventWithSetPattern_opt> pOpt);
DECL_EXPORT(SceUID, _sceKernelCreateMsgPipeWithLR, Ptr<const char> name, SceUInt32 type, SceUInt32 attr, Ptr<const SceKernelCreateMsgPipeWithLROpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelReceiveMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelSendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelSendMsgPipeVectorCB, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelTryReceiveMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelTrySendMsgPipeVector, SceUID msgPipeId, Ptr<const MsgPipeVector> vectors, SceUInt32 count, Ptr<const SceKernelMsgPipeVectorOpt> pOpt);
DECL_EXPORT(SceInt32, _sceKernelCancelMsgPipe, SceUID msgPipeId, Ptr<SceUInt32> pNumSendWaitThreads, Ptr<SceUInt32> pNumReceiveWaitThreads);
DECL_EXPORT(SceInt32, _sceKernelCancelMutex, SceUID mutexId, SceInt32 newCount, Ptr<SceUInt32> pNumWaitThreads);
DECL_EXPORT(SceInt32, _sceKernelCancelRWLock, SceUID rwLockId, Ptr<SceUInt32> pNumReadWaitThreads, Ptr<SceUInt32> pNumWriteWaitThreads, SceInt32 flag);
DECL_EXPORT(SceInt32, _sceKernelCancelTimer, SceUID timerId, Ptr<SceUInt32> pNumWaitThreads);
DECL_EXPORT(SceUID, _sceKernelRegisterThreadEventHandler, Ptr<const char> name, SceUID thread_mask, SceUInt32 mask, Ptr<sceKernelRegisterThreadEventHandlerOpt> opt);
DECL_EXPORT(int, _sceKernelWaitThreadEnd, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout);
DECL_EXPORT(int, _sceKernelWaitThreadEndCB, SceUID thid, Ptr<SceInt32> stat, Ptr<SceUInt32> timeout);
DECL_EXPORT(int, _sceKernelWaitSignal, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout);
DECL_EXPORT(int, _sceKernelWaitSignalCB, uint32_t unknown, uint32_t delay, Ptr<SceUInt32> timeout);
DECL_EXPORT(int, _sceKernelSetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo);
DECL_EXPORT(int, _sceKernelGetThreadContextForVM, SceUID threadId, Ptr<SceKernelThreadCpuRegisterInfo> pCpuRegisterInfo, Ptr<SceKernelThreadVfpRegisterInfo> pVfpRegisterInfo);
DECL_EXPORT(int, sceKernelResumeThreadForVM, SceUID threadId);
DECL_EXPORT(int, sceKernelSuspendThreadForVM, SceUID threadId);
DECL_EXPORT(int, sceKernelUnlockMutex, SceUID mutexid, int unlock_count);

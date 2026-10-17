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

#include <appmgr/functions.h>
#include <kernel/types.h>
#include <module/module.h>

DECL_EXPORT(SceInt32, _sceAppMgrGetAppMgrState, Ptr<void> state);
DECL_EXPORT(SceInt32, _sceAppMgrGetAppParam2, Ptr<SceAppMgrAppParam> app_param);
DECL_EXPORT(SceInt32, _sceAppMgrGetBudgetInfo, Ptr<SceKernelBudgetInfo> info);
DECL_EXPORT(int, _sceAppMgrGetRawPath, Ptr<const char> path, Ptr<char> resolved_path, int resolved_path_size);

DECL_EXPORT(SceInt32, __sceAppMgrGetAppState, Ptr<SceAppMgrAppState> appState, SceUInt32 sizeofSceAppMgrAppState, SceUInt32 buildVersion);
DECL_EXPORT(int, _sceAppMgrGetCurrentBgmState2, AppMgrBgmState *state);
DECL_EXPORT(int, sceAppMgrAcquireBgmPortWithPriority, int priority);
DECL_EXPORT(int, sceAppMgrSetBgmSubPriority, int enabled, int priority);
DECL_EXPORT(int, _sceAppMgrAppDataMount, int mountId, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrAppDataMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrWorkDirMount, int mountId, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrWorkDirMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrCaptureFrameBufIFTUByAppId, SceInt32 app_id, Ptr<const void> frame_buf);
DECL_EXPORT(int, _sceAppMgrCheckRifGD, Ptr<const char> path, Ptr<AppmgrLicenseInfo> info);
DECL_EXPORT(int, _sceAppMgrGameDataMount, Ptr<const char> appPath, Ptr<const char> patchPath, Ptr<const char> rifPath,
    Ptr<const AppmgrDataMountArguments> userArguments);
DECL_EXPORT(int, _sceAppMgrDestroyAppByName, Ptr<const char> name);
DECL_EXPORT(int, _sceAppMgrDeclareShellProcess2, Ptr<const char> app_name);
DECL_EXPORT(int, _sceAppMgrSetBgmProxyApp, Ptr<const char> app_name);
DECL_EXPORT(int, _sceAppMgrThemeDataMount, Ptr<const char> contentId, Ptr<const char> themePath, Ptr<const char> rifPath,
    Ptr<const AppmgrDataMountArguments> userArguments);
DECL_EXPORT(int, _sceAppMgrTrophyMount, int mountId, SceUID processId, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrTrophyMountById, int mountId, Ptr<const char> titleId, Ptr<char> mountPoint);
DECL_EXPORT(int, _sceAppMgrDrmOpen, const SceAppMgrDrmOpenParam *param);
DECL_EXPORT(int, _sceAppMgrDrmClose, const SceAppMgrDrmOpenParam *param);
DECL_EXPORT(int, sceAppMgrDrmOpen, const SceAppMgrDrmOpenParam *param);
DECL_EXPORT(int, sceAppMgrDrmClose, const SceAppMgrDrmOpenParam *param);
DECL_EXPORT(int, sceAppMgrSaveDataSlotCreate, SceAppMgrSaveDataSlot *data);
DECL_EXPORT(int, sceAppMgrSaveDataSlotDelete, SceAppMgrSaveDataSlotDelete *data);
DECL_EXPORT(int, sceAppMgrSaveDataSlotGetParam, SceAppMgrSaveDataSlot *data);
DECL_EXPORT(int, sceAppMgrSaveDataSlotSetParam, SceAppMgrSaveDataSlot *data);
DECL_EXPORT(int, sceAppMgrSaveDataAddMount, Ptr<const SceAppMgrSaveDataMountParam> param);
DECL_EXPORT(int, sceAppMgrSaveDataDataSave, SceAppMgrSaveDataData *data);
DECL_EXPORT(int, sceAppMgrSaveDataDataRemove, Ptr<SceAppMgrSaveDataDataDelete> data);
DECL_EXPORT(int, _sceAppMgrSaveDataAddMount, Ptr<const SceAppMgrSaveDataMountParam> param);
DECL_EXPORT(int, sceAppMgrSaveDataGetQuota, SceAppMgrSaveDataQuota *data);
DECL_EXPORT(SceInt32, sceAppMgrLoadSafeMemory, void *buffer, SceSize size, SceOff offset);
DECL_EXPORT(SceInt32, sceAppMgrSaveSafeMemory, const void *buffer, SceSize size, SceOff offset);
DECL_EXPORT(int, sceAppMgrUmount, Ptr<const char> mountPoint);
DECL_EXPORT(int, _sceAppMgrUmount, Ptr<const char> mountPoint);
DECL_EXPORT(SceInt32, _sceAppMgrAppParamGetString, int pid, int param, Ptr<char> string, Ptr<const sceAppMgrAppParamGetStringOptParam> optParam);
DECL_EXPORT(SceInt32, _sceAppMgrGetAppParam, Ptr<char> param);
DECL_EXPORT(int, _sceAppMgrReceiveEvent, Ptr<SceAppMgrEvent> event);
DECL_EXPORT(int, _sceAppMgrReceiveEventNum, Ptr<SceUInt32> eventNum);
DECL_EXPORT(int, _sceAppMgrReceiveSystemEvent, Ptr<SceAppMgrSystemEvent> systemEvent);
DECL_EXPORT(int, _sceAppMgrReceiveNotificationRequestForShell, Ptr<SceAppMgrNotificationRequest> request);
DECL_EXPORT(int, _sceAppMgrReceiveShellEvent, Ptr<SceAppMgrShellEvent> event);
DECL_EXPORT(int, _sceAppMgrSendNotificationRequest, Ptr<const SceAppMgrNotificationRequest> request, SceInt32 wait);
DECL_EXPORT(int, _sceAppMgrLaunchAppByName, int flags, Ptr<const char> name, Ptr<const char> param);
DECL_EXPORT(int, _sceAppMgrSetPowerSaveMode, SceInt32 mode, SceInt32 suspend_background_apps);
DECL_EXPORT(int, _sceAppMgrSetShellScreenOrientation, int orientation);
DECL_EXPORT(int, _sceAppMgrLaunchAppByName2, Ptr<const char> name, Ptr<const char> param, Ptr<const void> option);
DECL_EXPORT(int, _sceAppMgrLaunchAppByName2ndStage, SceInt32 app_id, Ptr<const char> path,
    SceUInt32 budget_size, Ptr<const AppMgrLaunchAppByName2ndStageArgs> arguments);
DECL_EXPORT(int, _sceAppMgrLaunchAppByNameForShell, int flags, Ptr<const char> name,
    Ptr<const char> param, Ptr<void> arguments);
DECL_EXPORT(int, _sceAppMgrLaunchAppByUri, SceUInt32 flags, Ptr<const char> uri);
DECL_EXPORT(int, _sceAppMgrLaunchAppByUri2, Ptr<const char> uri, Ptr<const void> option);
DECL_EXPORT(SceInt32, _sceAppMgrLoadExec, Ptr<const char> appPath, Ptr<char> const argv[], Ptr<const SceAppMgrLoadExecOptParam> optParam);
DECL_EXPORT(SceInt32, _sceAppMgrMmsMount, SceInt32 id, Ptr<char> mount_point);
DECL_EXPORT(int, _sceAppMgrInstallDirMount, unsigned int mountId, Ptr<const char> id,
    Ptr<const void> keystone, Ptr<ScePfsRndDriveId> mountPoint);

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

#include "../SceAppMgr/SceAppMgr.h"

#include <appmgr/functions.h>
#include <config/config.h>
#include <emuenv/app_util.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/vfs.h>
#include <kernel/state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <packages/functions.h>
#include <packages/sfo.h>

#include <modules/module_parent.h>
#include <util/find.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceAppMgrUser);

typedef struct SceSyscallArgs2 {
    SceUInt32 arg[2];
} SceSyscallArgs2;

EXPORT(SceInt32, _sceAppMgrGetAppState, Ptr<SceAppMgrAppState> appState, SceUInt32 sizeofSceAppMgrAppState, SceUInt32 buildVersion) {
    TRACY_FUNC(_sceAppMgrGetAppState, appState, sizeofSceAppMgrAppState, buildVersion);
    return CALL_EXPORT(__sceAppMgrGetAppState, appState, sizeofSceAppMgrAppState, buildVersion);
}

EXPORT(int, sceAppMgrAcidDirSet) {
    TRACY_FUNC(sceAppMgrAcidDirSet);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAcquireSoundOutExclusive3) {
    TRACY_FUNC(sceAppMgrAcquireSoundOutExclusive3);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAddContAddMount) {
    TRACY_FUNC(sceAppMgrAddContAddMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAddContMount) {
    TRACY_FUNC(sceAppMgrAddContMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAppDataMount, int mountId, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrAppDataMount, mountId, mountPoint.address());
    return CALL_EXPORT(_sceAppMgrAppDataMount, mountId, mountPoint);
}

EXPORT(int, sceAppMgrAppDataMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrAppDataMountById, mountId, id.address(), mountPoint.address());
    return CALL_EXPORT(_sceAppMgrAppDataMountById, mountId, id, mountPoint);
}

EXPORT(int, sceAppMgrAppMount) {
    TRACY_FUNC(sceAppMgrAppMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAppParamGetInt, int pid, int param, Ptr<SceInt32> value) {
    TRACY_FUNC(sceAppMgrAppParamGetInt, pid, param, value);
    return appmgr_get_app_param_int(emuenv, thread_id, pid, param, value, export_name);
}

EXPORT(SceInt32, sceAppMgrAppParamGetString, int pid, int param, Ptr<char> string, SceSize length) {
    TRACY_FUNC(sceAppMgrAppParamGetString, pid, param, string, length);
    return appmgr_get_app_param_string(emuenv, thread_id, pid, param, string, length, export_name);
}

EXPORT(int, sceAppMgrAppParamSetString) {
    TRACY_FUNC(sceAppMgrAppParamSetString);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAppUmount) {
    TRACY_FUNC(sceAppMgrAppUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrBgdlGetQueueStatus) {
    TRACY_FUNC(sceAppMgrBgdlGetQueueStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrCaptureFrameBufDMACByAppId) {
    TRACY_FUNC(sceAppMgrCaptureFrameBufDMACByAppId);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrCaptureFrameBufIFTUByAppId, SceInt32 app_id, Ptr<const void> frame_buf) {
    TRACY_FUNC(sceAppMgrCaptureFrameBufIFTUByAppId, app_id, frame_buf.address());
    return CALL_EXPORT(_sceAppMgrCaptureFrameBufIFTUByAppId, app_id, frame_buf);
}

EXPORT(int, sceAppMgrCheckRifGD, Ptr<const char> path, Ptr<void> dest, Ptr<SceSyscallArgs2> args) {
    TRACY_FUNC(sceAppMgrCheckRifGD, path.address(), dest.address(), args.address());
    return CALL_EXPORT(_sceAppMgrCheckRifGD, path, Ptr<AppmgrLicenseInfo>(dest.address()));
}

EXPORT(int, sceAppMgrContentInstallPeriodStart) {
    TRACY_FUNC(sceAppMgrContentInstallPeriodStart);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrContentInstallPeriodStop) {
    TRACY_FUNC(sceAppMgrContentInstallPeriodStop);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrConvertVs0UserDrivePath, Ptr<const char> source_path, Ptr<char> dest_path, SceSize dest_len) {
    TRACY_FUNC(sceAppMgrConvertVs0UserDrivePath, source_path, dest_path.address(), dest_len);
    return appmgr_convert_vs0_user_drive_path(emuenv, thread_id, source_path, dest_path, dest_len);
}

EXPORT(int, sceAppMgrDeclareShellProcess2, Ptr<const char> app_name) {
    TRACY_FUNC(sceAppMgrDeclareShellProcess2, app_name.address());
    return CALL_EXPORT(_sceAppMgrDeclareShellProcess2, app_name);
}

EXPORT(int, sceAppMgrDestroyAppByName, Ptr<const char> appName) {
    TRACY_FUNC(sceAppMgrDestroyAppByName, appName.address());
    return CALL_EXPORT(_sceAppMgrDestroyAppByName, appName);
}

EXPORT(int, sceAppMgrDrmClose, const SceAppMgrDrmOpenParam *param) {
    TRACY_FUNC(sceAppMgrDrmClose, param);
    return CALL_EXPORT(_sceAppMgrDrmClose, param);
}

EXPORT(int, sceAppMgrDrmOpen, const SceAppMgrDrmOpenParam *param) {
    TRACY_FUNC(sceAppMgrDrmOpen, param);
    return CALL_EXPORT(_sceAppMgrDrmOpen, param);
}

EXPORT(int, sceAppMgrForceUmount) {
    TRACY_FUNC(sceAppMgrForceUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGameDataMount, Ptr<const char> appPath, Ptr<const char> patchPath, Ptr<const char> rifPath, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrGameDataMount, appPath.address(), patchPath.address(), rifPath.address(), mountPoint.address());
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    constexpr size_t arguments_size = sizeof(AppmgrDataMountArguments);
    const Ptr<AppmgrDataMountArguments> user_arguments(thread->cpu->stack_alloc(arguments_size));
    auto *arguments = user_arguments.get(thread->cpu->mem);
    if (!arguments) {
        thread->cpu->stack_free(arguments_size);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    *arguments = {};
    arguments->mountPoint = mountPoint;
    const int result = CALL_EXPORT(_sceAppMgrGameDataMount, appPath, patchPath, rifPath,
        user_arguments.cast<const AppmgrDataMountArguments>());
    thread->cpu->stack_free(arguments_size);
    return result;
}

EXPORT(int, sceAppMgrGetAppInfo) {
    TRACY_FUNC(sceAppMgrGetAppInfo);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAppMgrGetAppMgrState, Ptr<void> state) {
    TRACY_FUNC(sceAppMgrGetAppMgrState, state.address());
    return CALL_EXPORT(_sceAppMgrGetAppMgrState, state);
}

EXPORT(SceInt32, sceAppMgrGetAppParam, Ptr<char> param) {
    TRACY_FUNC(sceAppMgrGetAppParam, param);
    return CALL_EXPORT(_sceAppMgrGetAppParam, param);
}

EXPORT(SceInt32, sceAppMgrGetAppParam2, Ptr<SceAppMgrAppParam> app_param) {
    TRACY_FUNC(sceAppMgrGetAppParam2, app_param.address());
    return CALL_EXPORT(_sceAppMgrGetAppParam2, app_param);
}

EXPORT(int, sceAppMgrGetBootParam) {
    TRACY_FUNC(sceAppMgrGetBootParam);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAppMgrGetBudgetInfo, Ptr<SceKernelBudgetInfo> info) {
    TRACY_FUNC(sceAppMgrGetBudgetInfo, info);
    return CALL_EXPORT(_sceAppMgrGetBudgetInfo, info);
}

EXPORT(int, sceAppMgrGetCoredumpStateForShell) {
    TRACY_FUNC(sceAppMgrGetCoredumpStateForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetCurrentBgmState) {
    TRACY_FUNC(sceAppMgrGetCurrentBgmState);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetCurrentBgmState2, AppMgrBgmState *state) {
    TRACY_FUNC(sceAppMgrGetCurrentBgmState2, state);
    return CALL_EXPORT(_sceAppMgrGetCurrentBgmState2, state);
}

EXPORT(int, sceAppMgrGetDevInfo, const char *dev, uint64_t *max_size, uint64_t *free_size) {
    TRACY_FUNC(sceAppMgrGetDevInfo, dev, max_size, free_size);
    return appmgr_get_device_info(emuenv, dev, max_size, free_size);
}

EXPORT(int, sceAppMgrGetFgAppInfo) {
    TRACY_FUNC(sceAppMgrGetFgAppInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetIdByName) {
    TRACY_FUNC(sceAppMgrGetIdByName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetMediaTypeFromDrive) {
    TRACY_FUNC(sceAppMgrGetMediaTypeFromDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetMediaTypeFromDriveByPid) {
    TRACY_FUNC(sceAppMgrGetMediaTypeFromDriveByPid);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetMountProcessNum) {
    TRACY_FUNC(sceAppMgrGetMountProcessNum);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetNameById) {
    TRACY_FUNC(sceAppMgrGetNameById);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetPfsDrive) {
    TRACY_FUNC(sceAppMgrGetPfsDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetPidListForShell, Ptr<SceUID> pid_list, SceUInt32 count) {
    TRACY_FUNC(sceAppMgrGetPidListForShell, pid_list, count);
    return appmgr_get_pid_list_for_shell(emuenv, thread_id, pid_list, count);
}

EXPORT(int, sceAppMgrGetRawPath, Ptr<const char> path, Ptr<char> resolved_path, int resolved_path_size) {
    TRACY_FUNC(sceAppMgrGetRawPath, resolved_path, path, resolved_path_size);
    return appmgr_get_raw_path(emuenv, thread_id, path, resolved_path, resolved_path_size, export_name);
}

EXPORT(int, sceAppMgrGetRawPathOfApp0ByAppIdForShell) {
    TRACY_FUNC(sceAppMgrGetRawPathOfApp0ByAppIdForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetRawPathOfApp0ByPidForShell) {
    TRACY_FUNC(sceAppMgrGetRawPathOfApp0ByPidForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetRecommendedScreenOrientation, Ptr<SceUInt32> orientation) {
    TRACY_FUNC(sceAppMgrGetRecommendedScreenOrientation, orientation.address());
    return appmgr_get_recommended_screen_orientation(emuenv, thread_id, orientation);
}

EXPORT(int, sceAppMgrGetRunningAppIdListForShell, Ptr<SceInt32> app_ids, SceUInt32 count) {
    TRACY_FUNC(sceAppMgrGetRunningAppIdListForShell, app_ids, count);
    return appmgr_get_running_app_id_list(emuenv, thread_id, app_ids, count);
}

EXPORT(int, sceAppMgrGetSaveDataInfo, Ptr<const char> path, Ptr<char> title_id, SceInt32 force_mount, SceInt32 option) {
    TRACY_FUNC(sceAppMgrGetSaveDataInfo, path, title_id, force_mount, option);
    return appmgr_get_save_data_info(emuenv, thread_id, export_name);
}

EXPORT(int, sceAppMgrGetSaveDataInfoForSpecialExport) {
    TRACY_FUNC(sceAppMgrGetSaveDataInfoForSpecialExport);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetStatusByAppId, int id, Ptr<SceAppMgrAppStatus> appStatus) {
    TRACY_FUNC(sceAppMgrGetStatusByAppId, id, appStatus.address());
    return appmgr_get_status_by_app_id(emuenv, thread_id, id, appStatus, export_name);
}

EXPORT(int, sceAppMgrGetStatusById, int id, SceAppMgrAppStatus *appStatus) {
    TRACY_FUNC(sceAppMgrGetStatusById, id, appStatus);
    return appmgr_get_status_by_id(emuenv, id, appStatus, export_name);
}

EXPORT(int, sceAppMgrGetStatusByName, Ptr<const char> appName, Ptr<SceAppMgrAppStatus> appStatus) {
    TRACY_FUNC(sceAppMgrGetStatusByName, appName.address(), appStatus.address());
    return appmgr_get_status_by_name(emuenv, thread_id, appName, appStatus, export_name);
}

EXPORT(int, sceAppMgrGetSystemDataFilePlayReady) {
    TRACY_FUNC(sceAppMgrGetSystemDataFilePlayReady);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetUserDirPath, int partition_id, Ptr<char> userDirPath, SceSize path_maxlen) {
    TRACY_FUNC(sceAppMgrGetUserDirPath, partition_id, userDirPath, path_maxlen);
    return appmgr_get_user_dir_path(emuenv, thread_id, partition_id, userDirPath, path_maxlen, export_name);
}

EXPORT(int, sceAppMgrGetUserDirPathById) {
    TRACY_FUNC(sceAppMgrGetUserDirPathById);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetVs0UserDataDrive) {
    TRACY_FUNC(sceAppMgrGetVs0UserDataDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetVs0UserModuleDrive) {
    TRACY_FUNC(sceAppMgrGetVs0UserModuleDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrInitSafeMemoryById) {
    TRACY_FUNC(sceAppMgrInitSafeMemoryById);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrInstallDirMount, int mountId, Ptr<const char> titleId, Ptr<const void> keystone,
    Ptr<ScePfsRndDriveId> mountPointOut) {
    TRACY_FUNC(sceAppMgrInstallDirMount, mountId, titleId.address(), keystone.address(), mountPointOut.address());
    LOG_DEBUG("sceAppMgrInstallDirMount: thread {}, mountId {}, titleId {}, keystone {}, mountPointOut {}",
        thread_id, mountId, to_debug_str(emuenv.mem, titleId),
        to_debug_str(emuenv.mem, keystone),
        to_debug_str(emuenv.mem, mountPointOut));
    return CALL_EXPORT(_sceAppMgrInstallDirMount, mountId, titleId, keystone, mountPointOut);
}

EXPORT(int, sceAppMgrIsCameraActive) {
    TRACY_FUNC(sceAppMgrIsCameraActive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrLaunchAppByName, int flags, Ptr<const char> name, Ptr<const char> param) {
    LOG_INFO("sceAppMgrLaunchAppByName entered: flags {}, name {}, param {}",
        log_hex(flags), log_hex(name.address()), log_hex(param.address()));
    TRACY_FUNC(sceAppMgrLaunchAppByName, flags, name.address(), param.address());
    const int result = CALL_EXPORT(_sceAppMgrLaunchAppByName, flags, name, param);
    LOG_INFO("sceAppMgrLaunchAppByName returned {}", log_hex(result));
    return result;
}

EXPORT(int, sceAppMgrLaunchAppByName2, Ptr<const char> name, Ptr<const char> param, Ptr<const void> option) {
    TRACY_FUNC(sceAppMgrLaunchAppByName2, name, param, option.address());
    return CALL_EXPORT(_sceAppMgrLaunchAppByName2, name, param, option);
}

EXPORT(int, sceAppMgrLaunchAppByName2ForShell) {
    TRACY_FUNC(sceAppMgrLaunchAppByName2ForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrLaunchAppByName2ndStage, SceInt32 app_id, Ptr<const char> path,
    SceUInt32 budget_size, SceUInt32 process_attr, Ptr<const void> option) {
    TRACY_FUNC(sceAppMgrLaunchAppByName2ndStage, app_id, path, budget_size, process_attr, option);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto arguments = alloc_block(thread->cpu->mem, sizeof(AppMgrLaunchAppByName2ndStageArgs), "AppMgr_launch_by_name_args");
    if (!arguments)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const AppMgrLaunchAppByName2ndStageArgs launch_args{ process_attr, option, {} };
    if (!write_guest_memory(thread->cpu->mem, arguments.get(), &launch_args, sizeof(launch_args)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return CALL_EXPORT(_sceAppMgrLaunchAppByName2ndStage, app_id, path, budget_size,
        arguments.get_ptr<const AppMgrLaunchAppByName2ndStageArgs>());
}

EXPORT(int, sceAppMgrLaunchAppByNameForShell, int flags, Ptr<const char> name, Ptr<const char> param) {
    TRACY_FUNC(sceAppMgrLaunchAppByNameForShell, flags, name, param);
    return CALL_EXPORT(_sceAppMgrLaunchAppByNameForShell, flags, name, param, Ptr<void>{});
}

EXPORT(int, sceAppMgrLaunchAppByPath4, Ptr<const char> path, Ptr<const char> title_id,
    SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr, Ptr<const void> option) {
    TRACY_FUNC(sceAppMgrLaunchAppByPath4, path, title_id, budget_size, param, process_attr, option);
    return appmgr_launch_app_by_path(emuenv, thread_id, path, title_id, budget_size, param,
        process_attr, option, export_name);
}

EXPORT(int, sceAppMgrLaunchAppByUri, SceUInt32 flags, Ptr<const char> uri) {
    TRACY_FUNC(sceAppMgrLaunchAppByUri, flags, uri.address());
    return CALL_EXPORT(_sceAppMgrLaunchAppByUri, flags, uri);
}

EXPORT(int, sceAppMgrLaunchAppByUri2, Ptr<const char> uri, Ptr<const void> option) {
    TRACY_FUNC(sceAppMgrLaunchAppByUri2, uri.address(), option.address());
    return CALL_EXPORT(_sceAppMgrLaunchAppByUri2, uri, option);
}

EXPORT(int, sceAppMgrLaunchVideoStreamingApp) {
    TRACY_FUNC(sceAppMgrLaunchVideoStreamingApp);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAppMgrLoadExec, Ptr<const char> appPath, Ptr<char> const argv[],
    Ptr<const SceAppMgrLoadExecOptParam> optParam) {
    TRACY_FUNC(sceAppMgrLoadExec, appPath, argv, optParam);
    return CALL_EXPORT(_sceAppMgrLoadExec, appPath, argv, optParam);
}

EXPORT(int, sceAppMgrLoadSaveDataSystemFile) {
    TRACY_FUNC(sceAppMgrLoadSaveDataSystemFile);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrLoopBackFormat) {
    TRACY_FUNC(sceAppMgrLoopBackFormat);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrLoopBackMount) {
    TRACY_FUNC(sceAppMgrLoopBackMount);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAppMgrMmsMount, SceInt32 id, char *mount_point) {
    TRACY_FUNC(sceAppMgrMmsMount, id, mount_point);
    return CALL_EXPORT(_sceAppMgrMmsMount, id, mount_point);
}

EXPORT(int, sceAppMgrOverwriteLaunchParamForShell, SceInt32 app_id, Ptr<const char> param) {
    TRACY_FUNC(sceAppMgrOverwriteLaunchParamForShell, app_id, param);
    return appmgr_overwrite_launch_param_for_shell(emuenv, thread_id, app_id, param);
}

EXPORT(int, sceAppMgrPeekLaunchParamForShell, SceInt32 app_id, Ptr<char> output) {
    TRACY_FUNC(sceAppMgrPeekLaunchParamForShell, app_id, output);
    return appmgr_peek_launch_param_for_shell(emuenv, thread_id, app_id, output);
}

EXPORT(int, sceAppMgrPhotoMount) {
    TRACY_FUNC(sceAppMgrPhotoMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrPhotoUmount) {
    TRACY_FUNC(sceAppMgrPhotoUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrPspSaveDataGetParams) {
    TRACY_FUNC(sceAppMgrPspSaveDataGetParams);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrPspSaveDataRead) {
    TRACY_FUNC(sceAppMgrPspSaveDataRead);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrPspSaveDataRootMount) {
    TRACY_FUNC(sceAppMgrPspSaveDataRootMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReceiveEvent, Ptr<SceAppMgrEvent> event) {
    TRACY_FUNC(sceAppMgrReceiveEvent, event.address());
    return CALL_EXPORT(_sceAppMgrReceiveEvent, event);
}

EXPORT(int, sceAppMgrReceiveEventNum, Ptr<SceUInt32> eventNum) {
    TRACY_FUNC(sceAppMgrReceiveEventNum, eventNum.address());
    return CALL_EXPORT(_sceAppMgrReceiveEventNum, eventNum);
}

EXPORT(int, sceAppMgrReceiveNotificationRequestForShell, Ptr<SceAppMgrNotificationRequest> request) {
    TRACY_FUNC(sceAppMgrReceiveNotificationRequestForShell, request.address());
    return CALL_EXPORT(_sceAppMgrReceiveNotificationRequestForShell, request);
}

EXPORT(int, sceAppMgrReceiveShellEvent, Ptr<SceAppMgrShellEvent> event) {
    TRACY_FUNC(sceAppMgrReceiveShellEvent, event);
    return CALL_EXPORT(_sceAppMgrReceiveShellEvent, event);
}

EXPORT(int, sceAppMgrReceiveSystemEvent, SceAppMgrSystemEvent *systemEvent) {
    TRACY_FUNC(sceAppMgrReceiveSystemEvent, systemEvent);
    systemEvent->systemEvent = SCE_APPMGR_SYSTEMEVENT_ON_RESUME;
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataAddMount, Ptr<const SceAppMgrSaveDataMountParam> param) {
    TRACY_FUNC(sceAppMgrSaveDataAddMount, param.address());
    return CALL_EXPORT(_sceAppMgrSaveDataAddMount, param);
}

EXPORT(int, sceAppMgrSaveDataDataRemove, Ptr<SceAppMgrSaveDataDataDelete> data) {
    TRACY_FUNC(sceAppMgrSaveDataDataRemove, data);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    auto &mem = context->thread->cpu->mem;
    if (!data || !is_valid_addr_len(mem, data.address(), sizeof(SceAppMgrSaveDataDataDelete)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    auto *data_ptr = data.get(mem);
    if (data_ptr->size != sizeof(*data_ptr) || (data_ptr->file_count && !data_ptr->files)
        || (data_ptr->slot_id != UINT32_MAX && data_ptr->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const uint64_t files_size = uint64_t(data_ptr->file_count) * sizeof(SceAppUtilSaveDataRemoveItem);
    if (files_size > std::numeric_limits<uint32_t>::max()
        || uint64_t(data_ptr->files.address()) + files_size > uint64_t(std::numeric_limits<Address>::max()) + 1
        || (data_ptr->file_count && !is_valid_addr_len(mem, data_ptr->files.address(), static_cast<uint32_t>(files_size))))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    auto *files = data_ptr->files.get(mem);
    if (data_ptr->file_count && !files)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    SceAppUtilSaveDataFileSlot slot{};
    slot.id = data_ptr->slot_id;
    slot.slotParam = data_ptr->slot_param;
    const auto result = execute_savedata_data_remove(emuenv, mem, *context->io, data_ptr->slot_id == UINT32_MAX ? nullptr : &slot,
        files, data_ptr->file_count, &data_ptr->mount_point, export_name);
    if (result == static_cast<int>(SCE_APPUTIL_ERROR_PARAMETER))
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_INVALID_PARAMETER);
    return result != 0 ? RET_ERROR(result) : 0;
}

EXPORT(int, sceAppMgrSaveDataDataRemove2) {
    TRACY_FUNC(sceAppMgrSaveDataDataRemove2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataDataSave, SceAppMgrSaveDataData *data) {
    TRACY_FUNC(sceAppMgrSaveDataDataSave, data);
    if (!data || data->size != sizeof(*data) || (data->file_count && !data->files)
        || (data->slot_id != UINT32_MAX && data->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    SceAppUtilSaveDataFileSlot slot{};
    slot.id = data->slot_id;
    slot.slotParam = data->slot_param;
    const auto result = execute_savedata_data_save(emuenv, context->thread->cpu->mem, *context->io,
        data->slot_id == UINT32_MAX ? nullptr : &slot, data->files, data->file_count, &data->mount_point, &data->required_size_kib, export_name);
    if (result == static_cast<int>(SCE_APPUTIL_ERROR_PARAMETER))
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_INVALID_PARAMETER);
    return result != 0 ? RET_ERROR(result) : 0;
}

EXPORT(int, sceAppMgrSaveDataDataSave2) {
    TRACY_FUNC(sceAppMgrSaveDataDataSave2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataGetQuota, SceAppMgrSaveDataQuota *data) {
    TRACY_FUNC(sceAppMgrSaveDataGetQuota, data);
    if (!data || data->size != sizeof(*data))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const auto &io = *context->io;
    if (io.device_paths.savedata0.empty()) {
        LOG_ERROR("{}: savedata0 is not configured", export_name);
        return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }
    std::string savedata_max_size;
    if (!sfo::get_data_by_key(savedata_max_size, emuenv.sfo_handle, "SAVEDATA_MAX_SIZE"))
        savedata_max_size = "0";
    data->quota_size_kib = static_cast<SceSize>(std::strtoul(savedata_max_size.c_str(), nullptr, 10));
    data->used_size_kib = vfs::get_directory_used_size(VitaIoDevice::ux0, io.device_paths.savedata0, emuenv.vita_fs_path) / KiB(1);
    return 0;
}

EXPORT(int, sceAppMgrSaveDataMount) {
    TRACY_FUNC(sceAppMgrSaveDataMount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataSlotCreate, SceAppMgrSaveDataSlot *data) {
    TRACY_FUNC(sceAppMgrSaveDataSlotCreate, data);
    if (!data || data->size != sizeof(*data) || data->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const auto result = write_savedata_slot(emuenv, data->slot_id, &data->param.app_util, SaveDataSlotWriteMode::CreateOnly, nullptr, export_name, context->io);
    if (result == static_cast<int>(SCE_APPUTIL_ERROR_SAVEDATA_SLOT_EXISTS))
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_SLOT_EXISTS);
    return result != 0 ? RET_ERROR(result) : 0;
}

EXPORT(int, sceAppMgrSaveDataSlotDelete, SceAppMgrSaveDataSlotDelete *data) {
    TRACY_FUNC(sceAppMgrSaveDataSlotDelete, data);
    if (!data || data->size != sizeof(*data) || data->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const auto result = write_savedata_slot(emuenv, data->slot_id, nullptr, SaveDataSlotWriteMode::DeleteExisting, nullptr, export_name, context->io);
    if (result == static_cast<int>(SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND))
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_SLOT_NOT_FOUND);
    return result != 0 ? RET_ERROR(result) : 0;
}

EXPORT(int, sceAppMgrSaveDataSlotFileClose, Ptr<const char> mount_point) {
    TRACY_FUNC(sceAppMgrSaveDataSlotFileClose, mount_point);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    auto &mem = context->thread->cpu->mem;
    if (!mount_point)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!is_valid_addr_len(mem, mount_point.address(), sizeof("savedata0:")))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto *path = mount_point.get(mem);
    if (std::memcmp(path, "savedata0:", sizeof("savedata0:")) != 0
        && std::memcmp(path, "savedata1:", sizeof("savedata1:")) != 0)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    return 0;
}

EXPORT(int, sceAppMgrSaveDataSlotFileGetParam, SceUInt32 slot_id, Ptr<void> out) {
    TRACY_FUNC(sceAppMgrSaveDataSlotFileGetParam, slot_id, out);
    if (slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX || !out)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    auto &mem = context->thread->cpu->mem;
    if (!is_valid_addr_len(mem, out.address(), 0x400))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    auto *output = static_cast<uint8_t *>(out.get(mem));
    std::memset(output, 0, 0x400);
    SceAppUtilSaveDataSlotParam param{};
    const auto result = read_savedata_slot(emuenv, slot_id, param, export_name, context->io);
    if (result == SaveDataSlotReadResult::NotFound)
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_SLOT_NOT_FOUND);
    if (result == SaveDataSlotReadResult::Error)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    std::memcpy(output, &param, sizeof(param));
    return 0;
}

EXPORT(int, sceAppMgrSaveDataSlotFileOpen, Ptr<const char> mount_point, Ptr<void> out) {
    TRACY_FUNC(sceAppMgrSaveDataSlotFileOpen, mount_point, out);
    constexpr uint32_t file_info_size = 0x228;
    constexpr Address slot_flags_offset = 0x28;
    constexpr uint32_t slot_flags_size = 0x200;
    static_assert(slot_flags_offset + slot_flags_size == file_info_size);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    auto &mem = context->thread->cpu->mem;
    if (!mount_point)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!is_valid_addr_len(mem, mount_point.address(), sizeof("savedata0:")))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto *path = mount_point.get(mem);
    if (std::memcmp(path, "savedata0:", sizeof("savedata0:")) != 0
        && std::memcmp(path, "savedata1:", sizeof("savedata1:")) != 0)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (out && !is_valid_addr_len(mem, out.address(), file_info_size))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    SaveDataSlotReadResult result;
    if (out) {
        SaveDataSlotFlags flags{};
        result = read_savedata_slot_flags(emuenv, flags, export_name, context->io);
        if (result == SaveDataSlotReadResult::Found) {
            std::array<uint8_t, slot_flags_size> output_flags{};
            std::copy(flags.begin(), flags.end(), output_flags.begin());
            LOG_DEBUG("{}: save-data slot index reports {} present slot(s)", export_name,
                std::count_if(flags.begin(), flags.end(), [](uint8_t flag) { return flag != 0; }));
            if (!write_guest_memory(mem, out.address() + slot_flags_offset, output_flags.data(), static_cast<uint32_t>(output_flags.size())))
                return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
        }
    } else {
        result = check_savedata_slot_file(emuenv, export_name, context->io);
    }
    if (result == SaveDataSlotReadResult::NotFound)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    if (result == SaveDataSlotReadResult::Error)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    return 0;
}

EXPORT(int, sceAppMgrSaveDataSlotGetParam, SceAppMgrSaveDataSlot *data) {
    TRACY_FUNC(sceAppMgrSaveDataSlotGetParam, data);
    if (!data || data->size != sizeof(*data) || data->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const auto result = read_savedata_slot(emuenv, data->slot_id, data->param.app_util, export_name, context->io);
    if (result == SaveDataSlotReadResult::NotFound)
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_SLOT_NOT_FOUND);
    if (result == SaveDataSlotReadResult::Error)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    std::fill(std::begin(data->param.reserved), std::end(data->param.reserved), 0);
    return 0;
}

EXPORT(int, sceAppMgrSaveDataSlotGetStatus) {
    TRACY_FUNC(sceAppMgrSaveDataSlotGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataSlotInit) {
    TRACY_FUNC(sceAppMgrSaveDataSlotInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataSlotSetParam, SceAppMgrSaveDataSlot *data) {
    TRACY_FUNC(sceAppMgrSaveDataSlotSetParam, data);
    if (!data || data->size != sizeof(*data) || data->slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const auto result = write_savedata_slot(emuenv, data->slot_id, &data->param.app_util, SaveDataSlotWriteMode::Set, nullptr, export_name, context->io);
    if (result == static_cast<int>(SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND))
        return RET_ERROR(SCE_APPMGR_ERROR_SAVEDATA_SLOT_NOT_FOUND);
    return result != 0 ? RET_ERROR(result) : 0;
}

EXPORT(int, sceAppMgrSaveDataSlotSetStatus) {
    TRACY_FUNC(sceAppMgrSaveDataSlotSetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSaveDataUmount) {
    TRACY_FUNC(sceAppMgrSaveDataUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSendNotificationRequest, Ptr<const SceAppMgrNotificationRequest> request, SceInt32 wait) {
    TRACY_FUNC(sceAppMgrSendNotificationRequest, request.address(), wait);
    return CALL_EXPORT(_sceAppMgrSendNotificationRequest, request, wait);
}

EXPORT(int, sceAppMgrSendParam) {
    TRACY_FUNC(sceAppMgrSendParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSendSystemEvent) {
    TRACY_FUNC(sceAppMgrSendSystemEvent);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSendSystemEvent2) {
    TRACY_FUNC(sceAppMgrSendSystemEvent2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetBackRenderPortOwner, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrSetBackRenderPortOwner, app_id);
    return appmgr_set_back_render_port_owner(emuenv, thread_id, app_id);
}

EXPORT(int, sceAppMgrSetBgmProxyApp, Ptr<const char> app_name) {
    TRACY_FUNC(sceAppMgrSetBgmProxyApp, app_name);
    return CALL_EXPORT(_sceAppMgrSetBgmProxyApp, app_name);
}

EXPORT(int, sceAppMgrSetNetworkDisconnectionWarningDialogState) {
    TRACY_FUNC(sceAppMgrSetNetworkDisconnectionWarningDialogState);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetPowerSaveMode, int mode, int suspend_background_apps) {
    TRACY_FUNC(sceAppMgrSetPowerSaveMode, mode, suspend_background_apps);
    return CALL_EXPORT(_sceAppMgrSetPowerSaveMode, mode, suspend_background_apps);
}

EXPORT(int, sceAppMgrSetRecommendedScreenOrientationForShell) {
    TRACY_FUNC(sceAppMgrSetRecommendedScreenOrientationForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetShellScreenOrientation, int orientation) {
    TRACY_FUNC(sceAppMgrSetShellScreenOrientation, orientation);
    return CALL_EXPORT(_sceAppMgrSetShellScreenOrientation, orientation);
}

EXPORT(int, sceAppMgrSetSystemDataFile) {
    TRACY_FUNC(sceAppMgrSetSystemDataFile);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetSystemDataFilePlayReady) {
    TRACY_FUNC(sceAppMgrSetSystemDataFilePlayReady);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSystemParamDateTimeGetConf) {
    TRACY_FUNC(sceAppMgrSystemParamDateTimeGetConf);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSystemParamGetInt) {
    TRACY_FUNC(sceAppMgrSystemParamGetInt);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSystemParamGetString) {
    TRACY_FUNC(sceAppMgrSystemParamGetString);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrThemeDataMount, Ptr<const char> contentId, Ptr<const char> themePath, Ptr<const char> rifPath, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrThemeDataMount, contentId.address(), themePath.address(), rifPath.address(), mountPoint.address());
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    constexpr size_t arguments_size = sizeof(AppmgrDataMountArguments);
    const Ptr<AppmgrDataMountArguments> userArguments(thread->cpu->stack_alloc(arguments_size));
    auto *arguments = userArguments.get(mem);
    if (!arguments) {
        thread->cpu->stack_free(arguments_size);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    *arguments = {};
    arguments->mountPoint = mountPoint;
    const int result = CALL_EXPORT(_sceAppMgrThemeDataMount, contentId, themePath, rifPath,
        userArguments.cast<const AppmgrDataMountArguments>());
    thread->cpu->stack_free(arguments_size);
    return result;
}

EXPORT(int, sceAppMgrTrophyMount, int mountId, SceUID processId, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrTrophyMount, mountId, processId, mountPoint.address());
    return CALL_EXPORT(_sceAppMgrTrophyMount, mountId, processId, mountPoint);
}

EXPORT(int, sceAppMgrTrophyMountById, int mountId, Ptr<const char> titleId, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrTrophyMountById, mountId, titleId.address(), mountPoint.address());
    return CALL_EXPORT(_sceAppMgrTrophyMountById, mountId, titleId, mountPoint);
}

EXPORT(int, sceAppMgrUmount, Ptr<const char> mountPoint) {
    TRACY_FUNC(sceAppMgrUmount, mountPoint.address());
    return CALL_EXPORT(_sceAppMgrUmount, mountPoint);
}

EXPORT(int, sceAppMgrUmountByPid) {
    TRACY_FUNC(sceAppMgrUmountByPid);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrUpdateSaveDataParam) {
    TRACY_FUNC(sceAppMgrUpdateSaveDataParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrWorkDirMount, int mountId, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrWorkDirMount, mountId, mountPoint.address());
    LOG_INFO("sceAppMgrWorkDirMount entered: mountId {}, mountPoint {}", log_hex(mountId), log_hex(mountPoint.address()));
    const int result = CALL_EXPORT(_sceAppMgrWorkDirMount, mountId, mountPoint);
    LOG_INFO("sceAppMgrWorkDirMount returned {}", log_hex(result));
    return result;
}

EXPORT(int, sceAppMgrWorkDirMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint) {
    TRACY_FUNC(sceAppMgrWorkDirMountById, mountId, id.address(), mountPoint.address());
    return CALL_EXPORT(_sceAppMgrWorkDirMountById, mountId, id, mountPoint);
}

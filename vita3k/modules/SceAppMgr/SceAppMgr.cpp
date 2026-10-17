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

#include "SceAppMgr.h"
#include "../SceDisplay/SceDisplay.h"
#include "../SceFios2Kernel/SceFios2Kernel.h"
#include "../SceProcessmgr/SceProcessmgr.h"
#include "../SceRegistryMgr/SceRegMgr.h"
#include "../SceSblACMgr/SceSblACMgrForDriver.h"
#include "SceSharedFb.h"
#include <appmgr/functions.h>

#include <app/functions.h>
#include <config/config.h>
#include <cpu/state.h>
#include <display/guest_frame.h>
#include <display/process_frames.h>
#include <gxm/functions.h>
#include <gxm/state.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <modules/module_parent.h>
#include <net/state.h>
#include <np/functions.h>
#include <np/state.h>
#include <packages/license.h>
#include <packages/sfo.h>
#include <renderer/state.h>
#include <util/string_utils.h>
#include <util/tracy.h>
#include <vfs/mounts.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

TRACY_MODULE_NAME(SceAppMgr);

LIBRARY_INIT(SceAppMgr) {
    emuenv.kernel.obj_store.create<AppMgrBgm>();
    emuenv.kernel.obj_store.create<AppMgrEvents>();
    emuenv.kernel.obj_store.create<AppMgrProcesses>();
}

EXPORT(SceInt32, __sceAppMgrGetAppState, Ptr<SceAppMgrAppState> appState, SceUInt32 sizeofSceAppMgrAppState, SceUInt32 buildVersion) {
    TRACY_FUNC(__sceAppMgrGetAppState, appState, sizeofSceAppMgrAppState, buildVersion);
    return appmgr_get_app_state(emuenv, thread_id, appState, sizeofSceAppMgrAppState, buildVersion, export_name);
}

EXPORT(int, _sceAppMgrAcidDirSet) {
    TRACY_FUNC(_sceAppMgrAcidDirSet);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAcquireSoundOutExclusive3) {
    TRACY_FUNC(_sceAppMgrAcquireSoundOutExclusive3);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAddContAddMount) {
    TRACY_FUNC(_sceAppMgrAddContAddMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAddContMount) {
    TRACY_FUNC(_sceAppMgrAddContMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAppDataMount, int mountId, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrAppDataMount, mountId, mountPoint.address());
    return appmgr_app_data_mount(emuenv, thread_id, mountId, mountPoint, export_name);
}

EXPORT(int, _sceAppMgrAppDataMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrAppDataMountById, mountId, id.address(), mountPoint.address());
    return appmgr_app_data_mount_by_id(emuenv, mountId, id, mountPoint, export_name);
}

EXPORT(int, _sceAppMgrAppMount) {
    TRACY_FUNC(_sceAppMgrAppMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAppParamGetInt, int pid, int param, Ptr<SceInt32> value) {
    TRACY_FUNC(_sceAppMgrAppParamGetInt, pid, param, value);
    return appmgr_get_app_param_int(emuenv, thread_id, pid, param, value, export_name);
}

EXPORT(SceInt32, _sceAppMgrAppParamGetString, int pid, int param, Ptr<char> string, Ptr<const sceAppMgrAppParamGetStringOptParam> optParam) {
    TRACY_FUNC(_sceAppMgrAppParamGetString, pid, param, string, optParam);
    return appmgr_get_app_param_string_from_options(emuenv, thread_id, pid, param, string, optParam, export_name);
}

EXPORT(int, _sceAppMgrAppParamSetString) {
    TRACY_FUNC(_sceAppMgrAppParamSetString);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrAppUmount) {
    TRACY_FUNC(_sceAppMgrAppUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrBgdlGetQueueStatus) {
    TRACY_FUNC(_sceAppMgrBgdlGetQueueStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrCaptureFrameBufDMACByAppId) {
    TRACY_FUNC(_sceAppMgrCaptureFrameBufDMACByAppId);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrCaptureFrameBufIFTUByAppId, SceInt32 app_id, Ptr<const void> frame_buf) {
    TRACY_FUNC(_sceAppMgrCaptureFrameBufIFTUByAppId, app_id, frame_buf.address());
    return appmgr_capture_framebuf_iftu_by_app_id(emuenv, thread_id, app_id, frame_buf, export_name);
}

EXPORT(int, _sceAppMgrCheckRifGD, Ptr<const char> path, Ptr<AppmgrLicenseInfo> info) {
    TRACY_FUNC(_sceAppMgrCheckRifGD, path.address(), info.address());
    return appmgr_check_rif(emuenv, thread_id, path, info, export_name);
}

EXPORT(int, _sceAppMgrContentInstallPeriodStart) {
    TRACY_FUNC(_sceAppMgrContentInstallPeriodStart);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrContentInstallPeriodStop) {
    TRACY_FUNC(_sceAppMgrContentInstallPeriodStop);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrConvertVs0UserDrivePath) {
    TRACY_FUNC(_sceAppMgrConvertVs0UserDrivePath);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrDeclareShellProcess2, Ptr<const char> app_name) {
    TRACY_FUNC(_sceAppMgrDeclareShellProcess2, app_name.address());
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    return 0;
}

EXPORT(int, _sceAppMgrDestroyAppByName, Ptr<const char> name) {
    TRACY_FUNC(_sceAppMgrDestroyAppByName, name.address());
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_destroy_app_by_name(emuenv, thread_id, name, is_system_program, export_name);
}

EXPORT(int, _sceAppMgrDrmClose, const SceAppMgrDrmOpenParam *param) {
    TRACY_FUNC(_sceAppMgrDrmClose, param);
    return appmgr_drm_mount(emuenv, thread_id, param, false, export_name);
}

EXPORT(int, _sceAppMgrDrmOpen, const SceAppMgrDrmOpenParam *param) {
    TRACY_FUNC(_sceAppMgrDrmOpen, param);
    return appmgr_drm_mount(emuenv, thread_id, param, true, export_name);
}

EXPORT(int, _sceAppMgrForceUmount) {
    TRACY_FUNC(_sceAppMgrForceUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGameDataMount, Ptr<const char> appPath, Ptr<const char> patchPath, Ptr<const char> rifPath,
    Ptr<const AppmgrDataMountArguments> userArguments) {
    TRACY_FUNC(_sceAppMgrGameDataMount, appPath.address(), patchPath.address(), rifPath.address(), userArguments.address());
    return appmgr_game_data_mount(emuenv, thread_id, appPath, patchPath, rifPath, userArguments, export_name);
}

EXPORT(int, _sceAppMgrGetAppInfo) {
    TRACY_FUNC(_sceAppMgrGetAppInfo);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceAppMgrGetAppMgrState, Ptr<void> app_mgr_state) {
    TRACY_FUNC(_sceAppMgrGetAppMgrState, app_mgr_state.address());
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_get_app_mgr_state(emuenv, thread_id, app_mgr_state, is_system_program, export_name);
}

// The size sceAppMgrGetAppParam writes at most, without a terminator if the URI fills it
EXPORT(SceInt32, _sceAppMgrGetAppParam, Ptr<char> param) {
    TRACY_FUNC(_sceAppMgrGetAppParam, param);
    return appmgr_get_app_param(emuenv, thread_id, param, export_name);
}

EXPORT(SceInt32, _sceAppMgrGetAppParam2, Ptr<SceAppMgrAppParam> app_param) {
    TRACY_FUNC(_sceAppMgrGetAppParam2, app_param.address());
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_get_app_param2(emuenv, thread_id, app_param, is_system_program, export_name);
}

EXPORT(int, _sceAppMgrGetBootParam) {
    TRACY_FUNC(_sceAppMgrGetBootParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetBudgetInfo, Ptr<SceKernelBudgetInfo> info) {
    TRACY_FUNC(_sceAppMgrGetBudgetInfo, info);
    const auto budget_id = appmgr_get_budget_info_id(emuenv, thread_id,
        info, CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1);
    if (!budget_id)
        return RET_ERROR(budget_id.error());
    return CALL_EXPORT(ksceKernelGetBudgetInfo, *budget_id, info);
}

EXPORT(int, _sceAppMgrGetCoredumpStateForShell) {
    TRACY_FUNC(_sceAppMgrGetCoredumpStateForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetCurrentBgmState) {
    TRACY_FUNC(_sceAppMgrGetCurrentBgmState);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetCurrentBgmState2, AppMgrBgmState *state) {
    TRACY_FUNC(_sceAppMgrGetCurrentBgmState2, state);
    return appmgr_get_current_bgm_state(emuenv, thread_id, state, export_name);
}

EXPORT(int, _sceAppMgrGetDevInfo) {
    TRACY_FUNC(_sceAppMgrGetDevInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetFgAppInfo) {
    TRACY_FUNC(_sceAppMgrGetFgAppInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetIdByName) {
    TRACY_FUNC(_sceAppMgrGetIdByName);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetMediaTypeFromDrive) {
    TRACY_FUNC(_sceAppMgrGetMediaTypeFromDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetMediaTypeFromDriveByPid) {
    TRACY_FUNC(_sceAppMgrGetMediaTypeFromDriveByPid);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetMountProcessNum) {
    TRACY_FUNC(_sceAppMgrGetMountProcessNum);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetNameById) {
    TRACY_FUNC(_sceAppMgrGetNameById);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetPfsDrive) {
    TRACY_FUNC(_sceAppMgrGetPfsDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetPidListForShell) {
    TRACY_FUNC(_sceAppMgrGetPidListForShell);
    return UNIMPLEMENTED();
}

static int copy_raw_path_from_guest(MemState &mem, Ptr<const char> path, std::array<char, 292> &path_buffer, const char *export_name) {
    if (!path)
        return 0;
    for (size_t offset = 0; offset < path_buffer.size();) {
        const uint64_t address = static_cast<uint64_t>(path.address()) + offset;
        if (address > std::numeric_limits<Address>::max())
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        const auto guest_address = static_cast<Address>(address);
        const auto count = static_cast<uint32_t>(std::min<size_t>(path_buffer.size() - offset, GUEST_PAGE_SIZE - (guest_address % GUEST_PAGE_SIZE)));
        if (!read_guest_memory(mem, guest_address, path_buffer.data() + offset, count)) {
            LOG_ERROR("{}: invalid guest raw path at {}", export_name, log_hex(address));
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        }
        if (std::memchr(path_buffer.data() + offset, '\0', count))
            return 0;
        offset += count;
    }
    LOG_ERROR("{}: guest raw path exceeds {} bytes", export_name, path_buffer.size() - 1);
    return SCE_KERNEL_ERROR_NO_MEMORY;
}

EXPORT(int, _sceAppMgrGetRawPath, Ptr<const char> path, Ptr<char> resolved_path, int resolved_path_size) {
    TRACY_FUNC(_sceAppMgrGetRawPath, resolved_path.address(), path, resolved_path_size);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    std::array<char, 292> path_buffer{};
    const int copy_result = copy_raw_path_from_guest(mem, path, path_buffer, export_name);
    if (copy_result < 0)
        return RET_ERROR(copy_result);
    const SceUInt32 output_size = std::min(static_cast<SceUInt32>(resolved_path_size), 292u);
    std::array<char, 292> resolved_path_buffer{};
    const auto resolve = [&]() {
        struct PermissionRestore {
            ThreadState &thread;
            SceInt32 permission;
            ~PermissionRestore() { thread.change_permission(permission); }
        } restore{ *thread, thread->change_permission(128) };
        return CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriverWithBuffers, PROCESS_ID, 0,
            path ? path_buffer.data() : nullptr, resolved_path ? resolved_path_buffer.data() : nullptr, output_size);
    };
    const int result = resolve();
    const size_t resolved_length = std::min(std::strlen(resolved_path_buffer.data()) + 1, resolved_path_buffer.size());
    if (resolved_path && !write_guest_memory(mem, resolved_path.address(), resolved_path_buffer.data(), static_cast<uint32_t>(resolved_length))) {
        LOG_ERROR("{}: invalid guest raw path output at {}", export_name, log_hex(resolved_path.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, _sceAppMgrGetRawPathOfApp0ByAppIdForShell) {
    TRACY_FUNC(_sceAppMgrGetRawPathOfApp0ByAppIdForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetRawPathOfApp0ByPidForShell) {
    TRACY_FUNC(_sceAppMgrGetRawPathOfApp0ByPidForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetRecommendedScreenOrientation) {
    TRACY_FUNC(_sceAppMgrGetRecommendedScreenOrientation);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetRunningAppIdListForShell, Ptr<SceInt32> app_ids, SceUInt32 count, Ptr<const SceUInt32> arguments) {
    TRACY_FUNC(_sceAppMgrGetRunningAppIdListForShell, app_ids, count, arguments);
    return appmgr_get_running_app_id_list_from_arguments(emuenv, thread_id, app_ids, count, arguments);
}

EXPORT(int, _sceAppMgrGetSaveDataInfo) {
    TRACY_FUNC(_sceAppMgrGetSaveDataInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetSaveDataInfoForSpecialExport) {
    TRACY_FUNC(_sceAppMgrGetSaveDataInfoForSpecialExport);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetStatusByAppId) {
    TRACY_FUNC(_sceAppMgrGetStatusByAppId);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetStatusById) {
    TRACY_FUNC(_sceAppMgrGetStatusById);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetStatusByName) {
    TRACY_FUNC(_sceAppMgrGetStatusByName);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetSystemDataFilePlayReady) {
    TRACY_FUNC(_sceAppMgrGetSystemDataFilePlayReady);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetUserDirPath) {
    TRACY_FUNC(_sceAppMgrGetUserDirPath);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetUserDirPathById) {
    TRACY_FUNC(_sceAppMgrGetUserDirPathById);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetVs0UserDataDrive) {
    TRACY_FUNC(_sceAppMgrGetVs0UserDataDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrGetVs0UserModuleDrive) {
    TRACY_FUNC(_sceAppMgrGetVs0UserModuleDrive);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrInitSafeMemoryById) {
    TRACY_FUNC(_sceAppMgrInitSafeMemoryById);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrInstallDirMount, unsigned int mountId, Ptr<const char> id,
    Ptr<const void> keystone, Ptr<ScePfsRndDriveId> mountPoint) {
    TRACY_FUNC(_sceAppMgrInstallDirMount);
    return appmgr_install_dir_mount(emuenv, thread_id, mountId, id, keystone,
        Ptr<char>(mountPoint.address()), "_sceAppMgrInstallDirMount");
}

EXPORT(int, _sceAppMgrIsCameraActive) {
    TRACY_FUNC(_sceAppMgrIsCameraActive);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrLaunchAppByName, int flags, Ptr<const char> name, Ptr<const char> param) {
    TRACY_FUNC(_sceAppMgrLaunchAppByName, flags, name, param.address());
    return appmgr_launch_app_by_name(emuenv, thread_id, flags, name, param, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByName2, Ptr<const char> name, Ptr<const char> param, Ptr<const void> option) {
    TRACY_FUNC(_sceAppMgrLaunchAppByName2, name, param, option.address());
    return appmgr_launch_app_by_name2(emuenv, thread_id, name, param, option, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByName2ForShell) {
    TRACY_FUNC(_sceAppMgrLaunchAppByName2ForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrLaunchAppByName2ndStage, SceInt32 app_id, Ptr<const char> path,
    SceUInt32 budget_size, Ptr<const AppMgrLaunchAppByName2ndStageArgs> arguments) {
    TRACY_FUNC(_sceAppMgrLaunchAppByName2ndStage, app_id, path, budget_size, arguments);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto args = read_appmgr_launch_by_name_2nd_stage_args(thread->cpu->mem, arguments);
    if (!args)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return appmgr_launch_app_by_name_2nd_stage(emuenv, thread_id, app_id, path,
        budget_size, args->process_attr, args->option, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByNameForShell, int flags, Ptr<const char> name,
    Ptr<const char> param, Ptr<void> arguments) {
    TRACY_FUNC(_sceAppMgrLaunchAppByNameForShell, flags, name, param, arguments);
    return appmgr_launch_app_by_name_for_shell(emuenv, thread_id, flags, name, param, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByPath4, Ptr<const char> path, Ptr<const char> title_id,
    SceUInt32 budget_size, Ptr<const AppMgrLaunchAppByPathArgs> arguments) {
    TRACY_FUNC(_sceAppMgrLaunchAppByPath4, path, title_id, budget_size, arguments);
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("LaunchAppByPath4: unknown thread {}", thread_id);
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    const auto args = read_appmgr_launch_path_args(thread->cpu->mem, arguments);
    if (!args)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return appmgr_launch_app_by_path(emuenv, thread_id, path, title_id, budget_size, args->param,
        args->process_attr, args->option, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByUri, SceUInt32 flags, Ptr<const char> uri) {
    TRACY_FUNC(_sceAppMgrLaunchAppByUri, flags, uri.address());
    return appmgr_launch_app_by_uri(emuenv, thread_id, flags, uri, export_name);
}

EXPORT(int, _sceAppMgrLaunchAppByUri2, Ptr<const char> uri, Ptr<const void> option) {
    TRACY_FUNC(_sceAppMgrLaunchAppByUri2, uri.address(), option.address());
    return appmgr_launch_app_by_uri2(emuenv, thread_id, uri, option, export_name);
}

EXPORT(int, _sceAppMgrLaunchVideoStreamingApp) {
    TRACY_FUNC(_sceAppMgrLaunchVideoStreamingApp);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceAppMgrLoadExec, Ptr<const char> appPath, Ptr<char> const argv[],
    Ptr<const SceAppMgrLoadExecOptParam> optParam) {
    TRACY_FUNC(_sceAppMgrLoadExec, appPath, argv, optParam);
    if (optParam)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    return appmgr_load_exec(emuenv, thread_id, appPath, argv, export_name);
}

EXPORT(int, _sceAppMgrLoadSaveDataSystemFile) {
    TRACY_FUNC(_sceAppMgrLoadSaveDataSystemFile);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrLoopBackFormat) {
    TRACY_FUNC(_sceAppMgrLoopBackFormat);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrLoopBackMount) {
    TRACY_FUNC(_sceAppMgrLoopBackMount);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceAppMgrMmsMount, SceInt32 id, Ptr<char> mount_point) {
    TRACY_FUNC(_sceAppMgrMmsMount, id, mount_point);
    return appmgr_mms_mount(emuenv, thread_id, id, mount_point, export_name);
}

EXPORT(int, _sceAppMgrOverwriteLaunchParamForShell, SceInt32 app_id, Ptr<const char> param) {
    TRACY_FUNC(_sceAppMgrOverwriteLaunchParamForShell, app_id, param);
    return appmgr_overwrite_launch_param_for_shell(emuenv, thread_id, app_id, param);
}

EXPORT(int, _sceAppMgrPeekLaunchParamForShell, SceInt32 app_id, Ptr<char> output) {
    TRACY_FUNC(_sceAppMgrPeekLaunchParamForShell, app_id, output);
    return appmgr_peek_launch_param_for_shell(emuenv, thread_id, app_id, output);
}

EXPORT(int, _sceAppMgrPhotoMount) {
    TRACY_FUNC(_sceAppMgrPhotoMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrPhotoUmount) {
    TRACY_FUNC(_sceAppMgrPhotoUmount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrPspSaveDataGetParams) {
    TRACY_FUNC(_sceAppMgrPspSaveDataGetParams);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrPspSaveDataRead) {
    TRACY_FUNC(_sceAppMgrPspSaveDataRead);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrPspSaveDataRootMount) {
    TRACY_FUNC(_sceAppMgrPspSaveDataRootMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrReceiveEvent, Ptr<SceAppMgrEvent> event) {
    TRACY_FUNC(_sceAppMgrReceiveEvent, event.address());
    return appmgr_receive_event(emuenv, thread_id, event, export_name);
}

EXPORT(int, _sceAppMgrReceiveEventNum, Ptr<SceUInt32> eventNum) {
    TRACY_FUNC(_sceAppMgrReceiveEventNum, eventNum.address());
    return appmgr_receive_event_num(emuenv, thread_id, eventNum, export_name);
}

EXPORT(int, _sceAppMgrReceiveNotificationRequestForShell, Ptr<SceAppMgrNotificationRequest> request) {
    TRACY_FUNC(_sceAppMgrReceiveNotificationRequestForShell, request.address());
    return appmgr_receive_shell_notification(emuenv, thread_id, request);
}

EXPORT(int, _sceAppMgrReceiveShellEvent, Ptr<SceAppMgrShellEvent> event) {
    TRACY_FUNC(_sceAppMgrReceiveShellEvent, event);
    return appmgr_receive_shell_event(emuenv, thread_id, event, export_name);
}

EXPORT(int, _sceAppMgrReceiveSystemEvent, Ptr<SceAppMgrSystemEvent> systemEvent) {
    TRACY_FUNC(_sceAppMgrReceiveSystemEvent, systemEvent);
    if (!systemEvent)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceAppMgrSystemEvent event{};
    if (!write_guest_memory(thread->cpu->mem, systemEvent.address(), &event, sizeof(event)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    STUBBED("No queued system events");
    return SCE_APPMGR_ERROR_STATE;
}

EXPORT(int, _sceAppMgrSaveDataAddMount, Ptr<const SceAppMgrSaveDataMountParam> param) {
    TRACY_FUNC(_sceAppMgrSaveDataAddMount, param.address());
    return appmgr_save_data_add_mount(emuenv, thread_id, param, export_name);
}

EXPORT(int, _sceAppMgrSaveDataDataRemove) {
    TRACY_FUNC(_sceAppMgrSaveDataDataRemove);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataDataRemove2) {
    TRACY_FUNC(_sceAppMgrSaveDataDataRemove2);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataDataSave) {
    TRACY_FUNC(_sceAppMgrSaveDataDataSave);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataDataSave2) {
    TRACY_FUNC(_sceAppMgrSaveDataDataSave2);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataGetQuota) {
    TRACY_FUNC(_sceAppMgrSaveDataGetQuota);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataMount) {
    TRACY_FUNC(_sceAppMgrSaveDataMount);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotCreate) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotCreate);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotDelete) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotDelete);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotFileClose) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotFileClose);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotFileGetParam) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotFileGetParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotFileOpen) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotFileOpen);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotGetParam) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotGetParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotGetStatus) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotInit) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotInit);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotSetParam) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotSetParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataSlotSetStatus) {
    TRACY_FUNC(_sceAppMgrSaveDataSlotSetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSaveDataUmount) {
    TRACY_FUNC(_sceAppMgrSaveDataUmount);
    return UNIMPLEMENTED();
}

static int get_trc_check_notify_enabled(EmuEnvState &emuenv, SceUID thread_id, bool &enabled) {
    struct TrcCheckNotifyArgs {
        char category[sizeof("/CONFIG/SHELL")];
        char name[sizeof("trc_check_notify")];
        SceInt32 value;
    };

    enabled = false;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    TrcCheckNotifyArgs args{ "/CONFIG/SHELL", "trc_check_notify", 0 };
    const GuestStackAlloc args_block(*thread->cpu, sizeof(args));
    auto *guest_args = Ptr<TrcCheckNotifyArgs>(args_block.address()).get(thread->cpu->mem);
    if (!guest_args) {
        LOG_ERROR("Failed to map RegMgr notification setting query on the guest stack");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    *guest_args = args;

    const Address args_address = args_block.address();
    const Address category_address = args_address + static_cast<Address>(offsetof(TrcCheckNotifyArgs, category));
    const Address name_address = args_address + static_cast<Address>(offsetof(TrcCheckNotifyArgs, name));
    const Address value_address = args_address + static_cast<Address>(offsetof(TrcCheckNotifyArgs, value));
    const int result = CALL_EXPORT(sceRegMgrGetKeyInt, Ptr<const char>(category_address),
        Ptr<const char>(name_address), Ptr<SceInt32>(value_address));
    enabled = result >= 0 && guest_args->value > 0;
    return 0;
}

EXPORT(int, _sceAppMgrSendNotificationRequest, Ptr<const SceAppMgrNotificationRequest> request, SceInt32 wait) {
    TRACY_FUNC(_sceAppMgrSendNotificationRequest, request.address(), wait);
    bool trc_check_notify_enabled = false;
    if (const int result = get_trc_check_notify_enabled(emuenv, thread_id, trc_check_notify_enabled); result < 0)
        return RET_ERROR(result);
    return appmgr_send_shell_notification(emuenv, thread_id, request, wait, trc_check_notify_enabled, export_name);
}

EXPORT(int, _sceAppMgrSendParam) {
    TRACY_FUNC(_sceAppMgrSendParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSendSystemEvent) {
    TRACY_FUNC(_sceAppMgrSendSystemEvent);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSendSystemEvent2) {
    TRACY_FUNC(_sceAppMgrSendSystemEvent2);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSetBackRenderPortOwner, SceInt32 app_id) {
    TRACY_FUNC(_sceAppMgrSetBackRenderPortOwner, app_id);
    return appmgr_set_back_render_port_owner(emuenv, thread_id, app_id);
}

EXPORT(int, _sceAppMgrSetBgmProxyApp, Ptr<const char> app_name) {
    TRACY_FUNC(_sceAppMgrSetBgmProxyApp, app_name);
    if (!emuenv.kernel.get_thread(thread_id) || !emuenv.kernel.get_thread_process_id(thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const int is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0);
    return appmgr_set_bgm_proxy_app(emuenv, thread_id, app_name, is_system_program, export_name);
}

EXPORT(int, _sceAppMgrSetNetworkDisconnectionWarningDialogState) {
    TRACY_FUNC(_sceAppMgrSetNetworkDisconnectionWarningDialogState);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSetPowerSaveMode, SceInt32 mode, SceInt32 suspend_background_apps) {
    TRACY_FUNC(_sceAppMgrSetPowerSaveMode, mode, suspend_background_apps);
    return appmgr_set_power_save_mode(emuenv, mode, suspend_background_apps);
}

EXPORT(int, _sceAppMgrSetRecommendedScreenOrientationForShell) {
    TRACY_FUNC(_sceAppMgrSetRecommendedScreenOrientationForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSetShellScreenOrientation, int orientation) {
    TRACY_FUNC(_sceAppMgrSetShellScreenOrientation, orientation);
    if (orientation < 1 || orientation > 4)
        return RET_ERROR(SCE_APPMGR_ERROR_PARAM);
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_set_shell_screen_orientation(emuenv, thread_id, orientation, is_system_program, export_name);
}

EXPORT(int, _sceAppMgrSetSystemDataFile) {
    TRACY_FUNC(_sceAppMgrSetSystemDataFile);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSetSystemDataFilePlayReady) {
    TRACY_FUNC(_sceAppMgrSetSystemDataFilePlayReady);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSystemParamDateTimeGetConf) {
    TRACY_FUNC(_sceAppMgrSystemParamDateTimeGetConf);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSystemParamGetInt) {
    TRACY_FUNC(_sceAppMgrSystemParamGetInt);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrSystemParamGetString) {
    TRACY_FUNC(_sceAppMgrSystemParamGetString);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrThemeDataMount, Ptr<const char> contentId, Ptr<const char> themePath, Ptr<const char> rifPath,
    Ptr<const AppmgrDataMountArguments> userArguments) {
    TRACY_FUNC(_sceAppMgrThemeDataMount, contentId.address(), themePath.address(), rifPath.address(), userArguments.address());
    return appmgr_theme_data_mount(emuenv, thread_id, contentId, themePath, rifPath, userArguments, export_name);
}

EXPORT(int, _sceAppMgrTrophyMount, int mountId, SceUID processId, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrTrophyMount, mountId, processId, mountPoint.address());
    return appmgr_trophy_mount(emuenv, thread_id, mountId, processId, mountPoint, export_name);
}

EXPORT(int, _sceAppMgrTrophyMountById, int mountId, Ptr<const char> titleId, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrTrophyMountById, mountId, titleId.address(), mountPoint.address());
    return appmgr_trophy_mount_by_id(emuenv, thread_id, mountId, titleId, mountPoint, export_name);
}

EXPORT(int, _sceAppMgrUmount, Ptr<const char> mountPoint) {
    TRACY_FUNC(_sceAppMgrUmount, mountPoint.address());
    return appmgr_umount(emuenv, thread_id, mountPoint, export_name);
}

EXPORT(int, _sceAppMgrUmountByPid) {
    TRACY_FUNC(_sceAppMgrUmountByPid);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrUpdateSaveDataParam) {
    TRACY_FUNC(_sceAppMgrUpdateSaveDataParam);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceAppMgrWorkDirMount, int mountId, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrWorkDirMount, mountId, mountPoint.address());
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_work_dir_mount(emuenv, thread_id, mountId, mountPoint, is_system_program, export_name);
}

EXPORT(int, _sceAppMgrWorkDirMountById, int mountId, Ptr<const char> id, Ptr<char> mountPoint) {
    TRACY_FUNC(_sceAppMgrWorkDirMountById, mountId, id.address(), mountPoint.address());
    return appmgr_work_dir_mount_by_id(emuenv, thread_id, mountId, id, mountPoint, export_name);
}

EXPORT(int, sceAppMgrAcquireBgmPort) {
    TRACY_FUNC(sceAppMgrAcquireBgmPort);
    return CALL_EXPORT(sceAppMgrAcquireBgmPortWithPriority, 256);
}

EXPORT(int, sceAppMgrAcquireBgmPortForMusicPlayer) {
    TRACY_FUNC(sceAppMgrAcquireBgmPortForMusicPlayer);
    return CALL_EXPORT(sceAppMgrAcquireBgmPortWithPriority, 130);
}

EXPORT(int, sceAppMgrAcquireBgmPortWithPriority, int priority) {
    TRACY_FUNC(sceAppMgrAcquireBgmPortWithPriority, priority);
    const int result = appmgr_acquire_bgm_port_with_priority(emuenv, thread_id, priority, export_name);
    return result < 0 ? RET_ERROR(result) : STUBBED("BGM priority arbitration, permissions and audio adoption are not emulated");
}

EXPORT(int, sceAppMgrAcquireBtrm) {
    TRACY_FUNC(sceAppMgrAcquireBtrm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAcquireSoundOutExclusive) {
    TRACY_FUNC(sceAppMgrAcquireSoundOutExclusive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrAcquireSoundOutExclusive2) {
    TRACY_FUNC(sceAppMgrAcquireSoundOutExclusive2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrActivateApp, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrActivateApp, app_id);
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    const SceInt32 result = appmgr_activate_app(emuenv, app_id);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, sceAppMgrDeactivateApp, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrDeactivateApp, app_id);
    return appmgr_deactivate_app(emuenv, thread_id, app_id, export_name);
}

EXPORT(int, sceAppMgrDeclareSystemChatApp) {
    TRACY_FUNC(sceAppMgrDeclareSystemChatApp);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrDestroyAppByAppId, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrDestroyAppByAppId, app_id);
    const bool is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) == 1;
    return appmgr_destroy_app_by_app_id_for_system(emuenv, thread_id, app_id, is_system_program, export_name);
}

EXPORT(int, sceAppMgrDestroyOtherApp) {
    TRACY_FUNC(sceAppMgrDestroyOtherApp);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrDestroyOtherAppByAppIdForShell, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrDestroyOtherAppByAppIdForShell, app_id);
    const int result = appmgr_destroy_other_apps(emuenv, thread_id, app_id, export_name);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, sceAppMgrDestroyOtherAppByPidForShell, SceUID process_id) {
    TRACY_FUNC(sceAppMgrDestroyOtherAppByPidForShell, process_id);
    return appmgr_destroy_other_app_by_pid(emuenv, thread_id, process_id, export_name);
}

EXPORT(int, sceAppMgrDump) {
    TRACY_FUNC(sceAppMgrDump);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrEnableCoredumpForTest) {
    TRACY_FUNC(sceAppMgrEnableCoredumpForTest);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrEnableDuckingOnSystemChat) {
    TRACY_FUNC(sceAppMgrEnableDuckingOnSystemChat);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrEnablePrioritizingSystemChat, int enable) {
    TRACY_FUNC(sceAppMgrEnablePrioritizingSystemChat, enable);
    return appmgr_set_app_mgr_state(emuenv, 0, static_cast<SceUInt32>(enable), export_name);
}

EXPORT(int, sceAppMgrExitToLiveboardForGameApp) {
    TRACY_FUNC(sceAppMgrExitToLiveboardForGameApp);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrFinishCoredumpForShell) {
    TRACY_FUNC(sceAppMgrFinishCoredumpForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetAppIdByAppId, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrGetAppIdByAppId, app_id);
    return appmgr_get_app_id_by_app_id(emuenv, thread_id, app_id);
}

EXPORT(int, sceAppMgrGetExtraAppParam) {
    TRACY_FUNC(sceAppMgrGetExtraAppParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGetProcessIdByAppIdForShell, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrGetProcessIdByAppIdForShell, app_id);
    return appmgr_get_process_id_by_app_id_for_shell(emuenv, thread_id, app_id, export_name);
}

EXPORT(int, sceAppMgrGetSystemDataFile, SceUInt32 location, Ptr<uint8_t> buffer, SceSize size) {
    TRACY_FUNC(sceAppMgrGetSystemDataFile, location, buffer, size);
    return appmgr_get_system_data_file(emuenv, thread_id, location, buffer, size, export_name);
}

EXPORT(int, sceAppMgrGrowMemory) {
    TRACY_FUNC(sceAppMgrGrowMemory);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrGrowMemory3) {
    TRACY_FUNC(sceAppMgrGrowMemory3);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrIsDevelopmentMode) {
    TRACY_FUNC(sceAppMgrIsDevelopmentMode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrIsGameBudgetAppPresent) {
    TRACY_FUNC(sceAppMgrIsGameBudgetAppPresent);
    if (!emuenv.kernel.get_thread(thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!emuenv.kernel.obj_store.get<AppMgrProcesses>()) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (find_game_budget_secondary_app(emuenv))
        return 1;
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    if (!primary) {
        LOG_ERROR("{}: primary process identity is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    return primary->is_game_budget();
}

EXPORT(int, sceAppMgrIsGameProgram) {
    TRACY_FUNC(sceAppMgrIsGameProgram);
    return 0;
}

EXPORT(int, sceAppMgrIsNonGameProgram) {
    TRACY_FUNC(sceAppMgrIsNonGameProgram);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return CALL_EXPORT(SceSblACMgrForDriver_6C5AB07F, 0);
}

EXPORT(int, sceAppMgrIsOtherAppPresent) {
    TRACY_FUNC(sceAppMgrIsOtherAppPresent);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrIsPidShellAndCrashed, SceUID pid) {
    TRACY_FUNC(sceAppMgrIsPidShellAndCrashed, pid);
    return appmgr_is_pid_shell_and_crashed(emuenv, thread_id, pid, export_name);
}

EXPORT(int, sceAppMgrIsPsNowClient) {
    TRACY_FUNC(sceAppMgrIsPsNowClient);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrLaunchAppCancel, SceInt32 app_id) {
    TRACY_FUNC(sceAppMgrLaunchAppCancel, app_id);
    const int result = appmgr_destroy_app_by_app_id(emuenv, thread_id, app_id, true, export_name);
    if (result < 0)
        return result;
    LOG_DEBUG("Shell cancelled pending app {}", log_hex(app_id));
    return result;
}

EXPORT(SceInt32, sceAppMgrLoadSafeMemory, void *buffer, SceSize size, SceOff offset) {
    TRACY_FUNC(sceAppMgrLoadSafeMemory, buffer, size, offset);
    return appmgr_safe_memory(emuenv, thread_id, buffer, size, offset, export_name, false);
}

EXPORT(int, sceAppMgrNotifyLiveBoardModeForGameApp) {
    TRACY_FUNC(sceAppMgrNotifyLiveBoardModeForGameApp);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrNotifyLiveBoardModeForShell) {
    TRACY_FUNC(sceAppMgrNotifyLiveBoardModeForShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrQuitApp, SceUID app_id) {
    TRACY_FUNC(sceAppMgrQuitApp, app_id);
    return appmgr_destroy_app_by_app_id(emuenv, thread_id, app_id, false, export_name);
}

EXPORT(int, sceAppMgrQuitForNonSuspendableApp) {
    TRACY_FUNC(sceAppMgrQuitForNonSuspendableApp);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReceiveShellEventNum) {
    TRACY_FUNC(sceAppMgrReceiveShellEventNum);
    return appmgr_receive_shell_event_num(emuenv, thread_id);
}

EXPORT(int, sceAppMgrReleaseBgmPort) {
    TRACY_FUNC(sceAppMgrReleaseBgmPort);
    return appmgr_release_bgm_port(emuenv, thread_id, export_name);
}

EXPORT(int, sceAppMgrReleaseBtrm) {
    TRACY_FUNC(sceAppMgrReleaseBtrm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReleaseSoundOutExclusive) {
    TRACY_FUNC(sceAppMgrReleaseSoundOutExclusive);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReleaseSoundOutExclusive2) {
    TRACY_FUNC(sceAppMgrReleaseSoundOutExclusive2);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReleaseSoundOutExclusive3) {
    TRACY_FUNC(sceAppMgrReleaseSoundOutExclusive3);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrRestoreBgmSettingForShell) {
    TRACY_FUNC(sceAppMgrRestoreBgmSettingForShell);
    return appmgr_restore_bgm_setting(emuenv, thread_id, export_name);
}

EXPORT(int, sceAppMgrRestoreDisplaySettingForShell) {
    TRACY_FUNC(sceAppMgrRestoreDisplaySettingForShell);
    return appmgr_restore_display_setting(emuenv, thread_id);
}

EXPORT(int, sceAppMgrResumeBgAppByShell) {
    TRACY_FUNC(sceAppMgrResumeBgAppByShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrReturnLiveAreaOperationResultForShell, SceInt32 result) {
    TRACY_FUNC(sceAppMgrReturnLiveAreaOperationResultForShell, result);
    if (!emuenv.kernel.get_thread(thread_id))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    LOG_DEBUG("Shell returned LiveArea operation result {}", log_hex(result));
    return 0;
}

EXPORT(int, sceAppMgrSaveDataGetCachedRequiredSizeKiB) {
    TRACY_FUNC(sceAppMgrSaveDataGetCachedRequiredSizeKiB);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceAppMgrSaveSafeMemory, const void *buffer, SceSize size, SceOff offset) {
    TRACY_FUNC(sceAppMgrSaveSafeMemory, buffer, size, offset);
    return appmgr_safe_memory(emuenv, thread_id, const_cast<void *>(buffer), size, offset, export_name, true);
}

EXPORT(int, sceAppMgrSendLiveBoardMode) {
    TRACY_FUNC(sceAppMgrSendLiveBoardMode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetAppProtectionModeOnMemoryShortage) {
    TRACY_FUNC(sceAppMgrSetAppProtectionModeOnMemoryShortage);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetBgmSubPriority, int enabled, int priority) {
    TRACY_FUNC(sceAppMgrSetBgmSubPriority, enabled, priority);
    return appmgr_set_bgm_sub_priority(emuenv, thread_id, enabled, priority, export_name);
}

EXPORT(int, sceAppMgrSetBgmSubPriorityForSystemChat, int enabled) {
    TRACY_FUNC(sceAppMgrSetBgmSubPriorityForSystemChat, enabled);
    return CALL_EXPORT(sceAppMgrSetBgmSubPriority, enabled, 194);
}

EXPORT(int, sceAppMgrSetDisplayMergeConf, SceUInt32 setting, SceUInt32 alpha) {
    TRACY_FUNC(sceAppMgrSetDisplayMergeConf, setting, alpha);
    if (!appmgr_update_display_merge_conf(emuenv, setting, alpha))
        return 0;
    const int result = CALL_EXPORT(SceDisplayForDriver_6B198052, 0, setting, alpha);
    return result < 0 ? result : CALL_EXPORT(SceDisplayForDriver_6B198052, 1, setting, alpha);
}

EXPORT(int, sceAppMgrSetFakeSettingBug51800) {
    TRACY_FUNC(sceAppMgrSetFakeSettingBug51800);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetInfobarState, int visibility, int color, int transparency) {
    TRACY_FUNC(sceAppMgrSetInfobarState, visibility, color, transparency);
    return appmgr_set_infobar_state(emuenv, thread_id, visibility, color, transparency);
}

EXPORT(int, sceAppMgrSetInfobarStateForCommonDialog, int visibility, int color, int transparency) {
    TRACY_FUNC(sceAppMgrSetInfobarStateForCommonDialog, visibility, color, transparency);
    if (visibility < 0 || visibility > 2 || color < 0 || color > 1 || transparency < 0 || transparency > 1)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    emuenv.appmgr_infobar_visibility.store(visibility, std::memory_order_relaxed);
    emuenv.appmgr_infobar_color.store(color, std::memory_order_relaxed);
    emuenv.appmgr_infobar_transparency.store(transparency, std::memory_order_relaxed);
    return 0;
}

EXPORT(int, sceAppMgrSetInfobarStateForShellByAppId) {
    TRACY_FUNC(sceAppMgrSetInfobarStateForShellByAppId);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetRecommendedScreenOrientationActivated) {
    TRACY_FUNC(sceAppMgrSetRecommendedScreenOrientationActivated);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetSystemImposeState) {
    TRACY_FUNC(sceAppMgrSetSystemImposeState);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSetSystemImposeState2, SceInt32 state) {
    TRACY_FUNC(sceAppMgrSetSystemImposeState2, state);
    return appmgr_set_app_mgr_state(emuenv, 0x14 / sizeof(SceUInt32), static_cast<SceUInt32>(state), export_name);
}

EXPORT(int, sceAppMgrSuspendBgAppByShell) {
    TRACY_FUNC(sceAppMgrSuspendBgAppByShell);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAppMgrSuspendUntilActivated) {
    TRACY_FUNC(sceAppMgrSuspendUntilActivated);
    return UNIMPLEMENTED();
}

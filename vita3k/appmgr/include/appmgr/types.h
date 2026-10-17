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

#include <emuenv/app_util.h>
#include <kernel/types.h>

#include <cstddef>
#include <cstdint>

enum SceAppMgrErrorCode : uint32_t {
    SCE_APPMGR_ERROR_INVALID_PARAMETER = 0x80800001,
    SCE_APPMGR_ERROR_NOT_MOUNTED = 0x80800002,
    SCE_APPMGR_ERROR_LICENSE_NOT_FOUND = 0x80800004,
    SCE_APPMGR_ERROR_PASSCODE_MISMATCH = 0x80800006,
    SCE_APPMGR_ERROR_ALREADY_MOUNTED = 0x80800003,
    SCE_APPMGR_ERROR_BUFFER_TOO_SMALL = 0x8080001F,
    SCE_APPMGR_ERROR_INVALID_APP_PATH = 0x8080000C,
    SCE_APPMGR_ERROR_INVALID_TITLE_ID = 0x8080000B,
    SCE_APPMGR_ERROR_INVALID_LICENSE = 0x80800010,
    SCE_APPMGR_ERROR_LICENSE_EXPIRED = 0x80800011,
    SCE_APPMGR_ERROR_LICENSE_NOT_STARTED = 0x80800018,
    SCE_APPMGR_ERROR_PERMISSION = 0x80800009,
    SCE_APPMGR_ERROR_INVALID_PARAMETER2 = 0x80801000,
    SCE_APPMGR_ERROR_INVALID_POINTER = 0x80801001,
    SCE_APPMGR_ERROR_PROCESS_NOT_FOUND = 0x80801002,
    SCE_APPMGR_ERROR_SYSTEM_DATA_READ = 0x808010F0,
    SCE_APPMGR_ERROR_INVALID_APP_PARAM = 0x80801042,
    SCE_APPMGR_ERROR_SAVEDATA_SLOT_EXISTS = 0x8080108a,
    SCE_APPMGR_ERROR_SAVEDATA_SLOT_NOT_FOUND = 0x8080108b,
    SCE_APPMGR_ERROR_SAVEDATA_INVALID_PARAMETER = 0x8080108e,
    SCE_APPMGR_ERROR_BUSY = 0x80802000,
    SCE_APPMGR_ERROR_APP_NOT_FOUND = 0x80802012,
    SCE_APPMGR_ERROR_STATE = 0x80802013,
    SCE_APPMGR_ERROR_APP_PARAM_READ = 0x80802015,
    SCE_APPMGR_ERROR_NULL_POINTER = 0x80802016,
    SCE_APPMGR_ERROR_PARAM = 0x80802002,
    SCE_APPMGR_ERROR_INVALID = 0x8080201A,
    SCE_APPMGR_ERROR_SHELL_ONLY = 0x8080201C,
    SCE_APPMGR_ERROR_TOO_LONG_ARGV = 0x8080201D,
    SCE_APPMGR_ERROR_INVALID_SELF_PATH = 0x8080201E,
    SCE_APPMGR_ERROR_NOEXEC = 0x8080201F,
    SCE_APPMGR_ERROR_NOT_SHELL = 0x8080201F,
    SCE_APPMGR_ERROR_NO_EVENT = 0x80802020,
    SCE_APPMGR_ERROR_NO_NOTIFICATION = 0x80802024,
    SCE_APPMGR_ERROR_GAME_BUDGET = 0x80802019,
    SCE_APPMGR_ERROR_BGM_PORT_BUSY = 0x80803000
};

struct SceAppMgrSaveDataMountParam {
    char title_id[16];
    char passcode[32];
    char mount_point[16];
};

static_assert(sizeof(SceAppMgrSaveDataMountParam) == 64);
static_assert(offsetof(SceAppMgrSaveDataMountParam, passcode) == 16);
static_assert(offsetof(SceAppMgrSaveDataMountParam, mount_point) == 48);

struct AppmgrLicenseInfo {
    char content_id[48];
    SceInt32 license_version;
    SceInt32 license_flags;
    SceInt32 flags;
    SceUInt32 sku_flags;
    SceUInt64 account_id;
    SceUInt64 flags2;
    SceUInt64 lic_start_time;
    SceUInt64 lic_exp_time;
    SceUInt8 klicense[16];
};

static_assert(sizeof(AppmgrLicenseInfo) == 0x70);
static_assert(offsetof(AppmgrLicenseInfo, license_version) == 0x30);
static_assert(offsetof(AppmgrLicenseInfo, license_flags) == 0x34);
static_assert(offsetof(AppmgrLicenseInfo, flags) == 0x38);
static_assert(offsetof(AppmgrLicenseInfo, sku_flags) == 0x3C);
static_assert(offsetof(AppmgrLicenseInfo, account_id) == 0x40);
static_assert(offsetof(AppmgrLicenseInfo, flags2) == 0x48);
static_assert(offsetof(AppmgrLicenseInfo, lic_start_time) == 0x50);
static_assert(offsetof(AppmgrLicenseInfo, lic_exp_time) == 0x58);
static_assert(offsetof(AppmgrLicenseInfo, klicense) == 0x60);

struct SceAppMgrEvent {
    SceUInt32 event;
    SceInt32 app_id;
    SceUInt8 param[56];
};

static_assert(sizeof(SceAppMgrEvent) == 64);

struct SceAppMgrAppParam {
    char param[1024];
    char source_app_name[32];
    SceUInt32 reserved[8];
};

static_assert(sizeof(SceAppMgrAppParam) == 1088);
static_assert(offsetof(SceAppMgrAppParam, source_app_name) == 1024);

struct SceAppMgrShellEvent {
    SceUInt32 event;
    union {
        struct {
            SceUID process_id;
            SceInt32 app_id;
        } loaded;
        struct {
            SceUID process_id;
            SceInt32 app_id;
            SceInt32 mode;
        } livearea_mode;
        struct {
            SceUID process_id;
            SceInt32 exit_reason;
            SceUID source_pid;
            SceInt32 self_quit;
            SceInt32 app_id;
            SceInt32 source_app_id;
            SceInt32 relaunch_pending;
            char app_name[32];
        } lifecycle;
        struct {
            SceInt32 app_ids[2];
        } launch_by_name;
        struct {
            SceUID process_id;
            SceInt32 livearea_type;
            SceInt32 app_id;
        } debugger_start;
        struct {
            SceUID process_id;
            SceInt32 result;
            SceInt32 app_id;
        } debugger_result;
        struct {
            SceUID process_id;
            SceInt32 app_id;
            SceInt32 progress_notification;
        } coredump;
        struct {
            SceInt32 old_app_id;
            SceInt32 new_app_id;
            SceUID old_process_id;
            SceUID new_process_id;
        } voice_chat;
        struct {
            SceInt32 app_id;
            SceInt32 error;
        } fatal_error;
        struct {
            SceInt32 app_id;
        } app_request;
        struct {
            SceInt32 operation;
            char app_name[32];
        } live_area;
        SceUInt8 reserved[60];
    } data;
};

static_assert(sizeof(SceAppMgrShellEvent) == 64);
static_assert(offsetof(SceAppMgrShellEvent, data) == 4);
static_assert(offsetof(SceAppMgrShellEvent, data.loaded.process_id) == 4);
static_assert(offsetof(SceAppMgrShellEvent, data.loaded.app_id) == 8);
static_assert(offsetof(SceAppMgrShellEvent, data.lifecycle.app_id) == 20);
static_assert(offsetof(SceAppMgrShellEvent, data.lifecycle.relaunch_pending) == 28);
static_assert(offsetof(SceAppMgrShellEvent, data.lifecycle.app_name) == 32);
static_assert(offsetof(SceAppMgrShellEvent, data.launch_by_name.app_ids[1]) == 8);
static_assert(offsetof(SceAppMgrShellEvent, data.debugger_start.app_id) == 12);
static_assert(offsetof(SceAppMgrShellEvent, data.debugger_result.result) == 8);
static_assert(offsetof(SceAppMgrShellEvent, data.debugger_result.app_id) == 12);
static_assert(offsetof(SceAppMgrShellEvent, data.coredump.progress_notification) == 12);
static_assert(offsetof(SceAppMgrShellEvent, data.voice_chat.new_process_id) == 16);
static_assert(offsetof(SceAppMgrShellEvent, data.fatal_error.error) == 8);
static_assert(offsetof(SceAppMgrShellEvent, data.app_request.app_id) == 4);
static_assert(offsetof(SceAppMgrShellEvent, data.livearea_mode.app_id) == 8);
static_assert(offsetof(SceAppMgrShellEvent, data.livearea_mode.mode) == 12);
static_assert(offsetof(SceAppMgrShellEvent, data.live_area.app_name) == 8);

struct SceAppMgrNotificationRequest {
    SceUInt32 type;
    SceUInt8 payload[60];
};

static_assert(sizeof(SceAppMgrNotificationRequest) == 64);
static_assert(offsetof(SceAppMgrNotificationRequest, payload) == 4);

enum SceAppMgrSystemEventType {
    SCE_APPMGR_SYSTEMEVENT_ON_RESUME = 0x10000003,
    SCE_APPMGR_SYSTEMEVENT_ON_STORE_PURCHASE = 0x10000004,
    SCE_APPMGR_SYSTEMEVENT_ON_NP_MESSAGE_ARRIVED = 0x10000005,
    SCE_APPMGR_SYSTEMEVENT_ON_STORE_REDEMPTION = 0x10000006
};

typedef struct SceAppMgrSystemEvent {
    SceInt32 systemEvent;
    SceUInt8 reserved[60];
} SceAppMgrSystemEvent;

struct SceAppMgrNetworkDisconnectionWarningDialogStateOptParam {
    SceUInt8 reserved[128];
};

static_assert(sizeof(SceAppMgrNetworkDisconnectionWarningDialogStateOptParam) == 128);

typedef struct SceAppMgrAppState {
    SceUInt32 systemEventNum;
    SceUInt32 appEventNum;
    SceBool isSystemUiOverlaid;
    SceUInt8 reserved[128 - sizeof(SceUInt32) * 2 - sizeof(SceBool)];
} SceAppMgrAppState;

typedef struct SceAppMgrLoadExecOptParam {
    int reserved[256 / 4];
} SceAppMgrLoadExecOptParam;

typedef struct sceAppMgrAppParamGetStringOptParam {
    SceSize length;
    int32_t reserved[3];
} sceAppMgrAppParamGetStringOptParam;

static_assert(sizeof(sceAppMgrAppParamGetStringOptParam) == 0x10);

struct SceAppMgrDrmOpenParam {
    uint32_t size;
    char dir_name[20];
    char mount_point[16];
};

static_assert(sizeof(SceAppMgrDrmOpenParam) == 0x28);

struct SceAppMgrSaveDataSlotParam {
    SceAppUtilSaveDataSlotParam app_util;
    uint8_t reserved[180];
};

static_assert(sizeof(SceAppMgrSaveDataSlotParam) == 0x400);

struct SceAppMgrSaveDataSlot {
    uint32_t size;
    uint32_t slot_id;
    SceAppMgrSaveDataSlotParam param;
    SceAppUtilMountPoint mount_point;
};

static_assert(sizeof(SceAppMgrSaveDataSlot) == 0x418);
static_assert(offsetof(SceAppMgrSaveDataSlot, mount_point) == 0x408);

struct SceAppMgrSaveDataSlotDelete {
    uint32_t size;
    uint32_t slot_id;
    SceAppUtilMountPoint mount_point;
};

struct SceAppMgrSaveDataQuota {
    uint32_t size;
    SceSize quota_size_kib;
    SceSize used_size_kib;
    SceAppUtilMountPoint mount_point;
};

struct SceAppMgrSaveDataData {
    uint32_t size;
    uint32_t slot_id;
    Ptr<SceAppUtilSaveDataSlotParam> slot_param;
    uint8_t reserved[32];
    Ptr<SceAppUtilSaveDataDataSaveItem> files;
    uint32_t file_count;
    SceAppUtilMountPoint mount_point;
    uint32_t reserved2;
    uint32_t required_size_kib;
};

struct SceAppMgrSaveDataDataDelete {
    uint32_t size;
    uint32_t slot_id;
    Ptr<SceAppUtilSaveDataSlotParam> slot_param;
    uint8_t reserved[32];
    Ptr<SceAppUtilSaveDataRemoveItem> files;
    uint32_t file_count;
    SceAppUtilMountPoint mount_point;
};

static_assert(sizeof(SceAppMgrSaveDataSlot) == 0x418);
static_assert(sizeof(SceAppMgrSaveDataSlotDelete) == 0x18);
static_assert(sizeof(SceAppMgrSaveDataData) == 0x4c);
static_assert(sizeof(SceAppMgrSaveDataDataDelete) == 0x44);
static_assert(sizeof(SceAppMgrSaveDataQuota) == 0x1c);
static_assert(offsetof(SceAppMgrSaveDataData, files) == 0x2c);
static_assert(offsetof(SceAppMgrSaveDataData, required_size_kib) == 0x48);

struct AppMgrInfobarState {
    SceUInt8 visibility;
    SceUInt8 color;
    SceUInt8 transparency;
    SceUInt8 reserved;
};

static_assert(sizeof(AppMgrInfobarState) == 4);

struct SceAppMgrAppStatus {
    SceUInt32 launchSourceProcessId;
    SceUInt32 launchMode;
    SceUInt32 protectionMode;
    char appName[32];
    SceUInt32 paramDeliveryHandled;
    SceUID appId;
    SceUID processId;
    SceUInt32 activated;
    SceUInt32 processRunRequested;
    SceUInt32 networkDisconnectionWarningDialogEnabled;
    SceUInt32 launchSourceAppId;
    AppMgrInfobarState infobar;
    SceUInt32 launchArgumentMarker;
    char bgmProxyAppName[32];
    uint8_t launchOrigin;
    uint8_t budgetType;
    uint8_t padding_72[2];
    uint32_t processAttr;
    uint32_t systemOrientation;
    uint32_t recommendedOrientationActivated;
};

static_assert(sizeof(SceAppMgrAppStatus) == 0x80);
static_assert(offsetof(SceAppMgrAppStatus, appName) == 0x0c);
static_assert(offsetof(SceAppMgrAppStatus, paramDeliveryHandled) == 0x2c);
static_assert(offsetof(SceAppMgrAppStatus, appId) == 0x30);
static_assert(offsetof(SceAppMgrAppStatus, processId) == 0x34);
static_assert(offsetof(SceAppMgrAppStatus, activated) == 0x38);
static_assert(offsetof(SceAppMgrAppStatus, processRunRequested) == 0x3c);
static_assert(offsetof(SceAppMgrAppStatus, networkDisconnectionWarningDialogEnabled) == 0x40);
static_assert(offsetof(SceAppMgrAppStatus, launchSourceAppId) == 0x44);
static_assert(offsetof(SceAppMgrAppStatus, infobar) == 0x48);
static_assert(offsetof(SceAppMgrAppStatus, launchArgumentMarker) == 0x4c);
static_assert(offsetof(SceAppMgrAppStatus, bgmProxyAppName) == 0x50);
static_assert(offsetof(SceAppMgrAppStatus, launchOrigin) == 0x70);
static_assert(offsetof(SceAppMgrAppStatus, budgetType) == 0x71);
static_assert(offsetof(SceAppMgrAppStatus, processAttr) == 0x74);
static_assert(offsetof(SceAppMgrAppStatus, systemOrientation) == 0x78);
static_assert(offsetof(SceAppMgrAppStatus, recommendedOrientationActivated) == 0x7c);

struct AppMgrLaunchOption {
    SceUInt32 size;
    SceUInt32 flags;
    char app_name[32];
    Ptr<void> status;
    SceUInt32 physical_contiguous_size;
    AppMgrInfobarState infobar;
    SceUInt32 launch_argument_marker;
    char proxy_app_name[32];
    SceUInt32 launch_origin;
    SceUInt32 reserved;
    Ptr<void> param_result;
    SceUInt32 use_common_dialog;
    SceUInt32 enlarge_game_memory_size;
    SceUInt32 trailing[5];
};

static_assert(sizeof(AppMgrLaunchOption) == 128);
static_assert(offsetof(AppMgrLaunchOption, param_result) == 96);

struct AppMgrLaunchAppByNameOption {
    SceUInt32 size;
    SceUInt32 launch_mode;
    SceUInt32 reserved;
    SceUID launch_callback_id;
    SceUID param_callback_id;
    SceInt32 creator_app_id;
    SceUInt32 eviction_threshold_class;
    SceUInt32 resume_creator_on_launch_failure;
    int8_t reserved_tail[32];
};

static_assert(sizeof(AppMgrLaunchAppByNameOption) == 64);
static_assert(offsetof(AppMgrLaunchAppByNameOption, launch_callback_id) == 12);
static_assert(offsetof(AppMgrLaunchAppByNameOption, reserved_tail) == 32);

struct AppMgrBgmState {
    int32_t bgmOutPortOwner;
    int32_t priority;
    int32_t subPriority;
    int32_t appId;
    uint32_t reserved[4];
};

static_assert(sizeof(AppMgrBgmState) == 0x20);
static_assert(offsetof(AppMgrBgmState, priority) == 0x04);
static_assert(offsetof(AppMgrBgmState, subPriority) == 0x08);
static_assert(offsetof(AppMgrBgmState, appId) == 0x0c);

struct AppmgrDataMountArguments {
    Ptr<char> mountPoint;
    SceUInt32 reserved[5];
};

static_assert(sizeof(AppmgrDataMountArguments) == 24);
static_assert(offsetof(AppmgrDataMountArguments, mountPoint) == 0);
static_assert(offsetof(AppmgrDataMountArguments, reserved) == 4);

/* the random drive name a PFS mount is reached by (vitasdk's name; no Sony name found) */
struct ScePfsRndDriveId {
    char drive_id[0x10];
};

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

#include <appmgr/state.h>
#include <appmgr/types.h>

#include <emuenv/app_util.h>

#include <array>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct EmuEnvState;
struct IOState;
struct MemState;
struct NpTrophyState;
struct SfoFile;

using AppMgrProcessRelaunchCallback = int (*)(EmuEnvState &emuenv, SceUID thread_id,
    SecondaryProcessLoadExec load_exec, const char *export_name);
AppMgrEvents *get_process_appmgr_events(EmuEnvState &emuenv, SceUID thread_id);
SecondaryAppUtilState *find_secondary_app_util_state(EmuEnvState &emuenv, const MemState &mem);
IOState *find_secondary_process_io(EmuEnvState &emuenv, const MemState &mem);
IOState *find_process_io(EmuEnvState &emuenv, const MemState &mem);
IOState *find_process_io_by_pid(EmuEnvState &emuenv, SceUID pid);
MemState *find_process_mem_by_pid(EmuEnvState &emuenv, SceUID pid);
NpTrophyState *find_process_trophy_state(EmuEnvState &emuenv, const MemState &mem);
bool is_secondary_process_id(EmuEnvState &emuenv, SceUID pid);
bool is_shell_caller(EmuEnvState &emuenv, SceUID thread_id);
std::expected<ProcessIoContext, SceInt32> get_process_io_context(EmuEnvState &emuenv, SceUID thread_id, const char *operation);
std::expected<ProcessNetworkContext, SceInt32> get_process_network_context(EmuEnvState &emuenv, SceUID thread_id, const char *operation);
IOState *begin_secondary_sysmodule_load(EmuEnvState &emuenv, const MemState &mem, SceUInt32 module_id);
void end_secondary_sysmodule_load(EmuEnvState &emuenv, const MemState &mem, SceUInt32 module_id);
SceUID open_secondary_process_terminal(EmuEnvState &emuenv, const MemState &mem, const char *path, int flags, const char *export_name);

int appmgr_receive_shell_event(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrShellEvent> event,
    const char *export_name);
void appmgr_queue_shell_event(AppMgrProcesses &processes, const SceAppMgrShellEvent &event);
int appmgr_destroy_secondary_process(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool pending_only, const char *export_name, SceInt32 exit_reason, bool relaunch_pending,
    bool system_program_authorized = false);
void appmgr_release_process_state(EmuEnvState &emuenv, MemState &mem);
void release_shared_fb_process_state(EmuEnvState &emuenv, const MemState &mem);
void set_shared_fb_shell_render_port(EmuEnvState &emuenv, SceUInt32 port);
AppMgrBudgetType appmgr_budget_type_for_launch(SceUInt32 budget_size);
int appmgr_arbitrate_launch_budget(EmuEnvState &emuenv, SceUID thread_id, SceUID excluded_app_id,
    AppMgrBudgetType budget_type, SceUInt32 process_attr, SceUInt32 enlarge_game_memory_size,
    const char *export_name);
int appmgr_destroy_other_apps(EmuEnvState &emuenv, SceUID thread_id, SceInt32 preserved_app_id,
    const char *export_name);
int appmgr_queue_secondary_process_exit(EmuEnvState &emuenv, SceUID thread_id, bool nonblocking = false);
int appmgr_queue_secondary_process_load_exec(EmuEnvState &emuenv, SceUID thread_id,
    std::string relative_self_path, std::vector<std::string> arguments, const char *export_name);
SceInt32 appmgr_load_exec(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_path, Ptr<char> const argv[],
    const char *export_name);
int appmgr_get_running_app_id_list(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceInt32> app_ids, SceUInt32 count);
int appmgr_get_pid_list_for_shell(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUID> pid_list, SceUInt32 count);
int appmgr_set_back_render_port_owner(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id);
int appmgr_capture_framebuf_iftu_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    Ptr<const void> frame_buf, const char *export_name);
int appmgr_queue_shell_notification(EmuEnvState &emuenv, const SceAppMgrNotificationRequest &request, SceInt32 wait,
    bool trc_check_notify_enabled, const char *export_name);
int appmgr_send_shell_notification(EmuEnvState &emuenv, SceUID thread_id, Ptr<const SceAppMgrNotificationRequest> request,
    SceInt32 wait, bool trc_check_notify_enabled, const char *export_name);
int appmgr_receive_shell_notification(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrNotificationRequest> request);
SceInt32 appmgr_start_background_app(EmuEnvState &emuenv, SceUID thread_id, SceUID app_id, bool event_slot_reserved,
    const char *export_name);
SceInt32 appmgr_activate_app(EmuEnvState &emuenv, SceInt32 app_id);
int appmgr_deactivate_app(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, const char *export_name);

std::optional<SecondaryAppStatus> find_secondary_app_by_id(EmuEnvState &emuenv, SceUID app_id, bool include_initial_id = false);
std::optional<SecondaryAppStatus> find_unloaded_app_by_id(EmuEnvState &emuenv, SceUID app_id);
std::optional<SecondaryAppStatus> find_secondary_app_by_pid(EmuEnvState &emuenv, SceUID pid);
std::optional<ProcessTitleInfo> find_process_title_info_by_pid(EmuEnvState &emuenv, SceUID pid);
std::optional<SecondaryAppStatus> find_active_secondary_app(EmuEnvState &emuenv);
std::optional<SecondaryAppStatus> find_game_budget_secondary_app(EmuEnvState &emuenv);
std::optional<SecondaryAppStatus> find_secondary_app_by_name(EmuEnvState &emuenv, std::string_view name);
SecondaryAppStatus make_secondary_app_status(const SecondaryProcess &process);

int appmgr_launch_app_by_name_for_shell(EmuEnvState &emuenv, SceUID thread_id, int flags, Ptr<const char> name,
    Ptr<const char> param, const char *export_name);
int appmgr_launch_app_by_uri(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 flags, Ptr<const char> uri,
    const char *export_name);
int appmgr_launch_app_by_uri2(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> uri,
    Ptr<const void> option, const char *export_name);
SceInt32 appmgr_start_secondary_process(EmuEnvState &emuenv, SecondaryProcess &process);
int appmgr_destroy_app_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool pending_only, const char *export_name, SceInt32 exit_reason = 0, bool relaunch_pending = false);
int appmgr_destroy_app_by_app_id_for_system(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool is_system_program, const char *export_name);
int appmgr_launch_app_by_name_2nd_stage(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, Ptr<const char> path,
    SceUInt32 budget_size, SceUInt32 process_attr, Ptr<const void> option, const char *export_name);
int appmgr_overwrite_launch_param_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, Ptr<const char> param);
int appmgr_peek_launch_param_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, Ptr<char> output);
int appmgr_launch_app_by_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<const char> title_id,
    SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr, Ptr<const void> option, const char *export_name,
    SceUInt32 launch_mode = 0, bool queue_launch_by_name_event = false, bool allow_firmware_caller = false,
    SecondaryProcessLoadExec *relaunch = nullptr, bool allow_option_flags = false, bool budget_size_known = true,
    CallbackPtr launch_callback = {});
int appmgr_relaunch_secondary_process(EmuEnvState &emuenv, SceUID thread_id,
    SecondaryProcessLoadExec load_exec, const char *export_name);
int appmgr_get_app_param_int(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param,
    Ptr<SceInt32> value, const char *export_name);
int appmgr_get_app_param_string(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param,
    Ptr<char> output, SceSize length, const char *export_name);
int appmgr_get_app_param_string_from_options(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param,
    Ptr<char> output, Ptr<const sceAppMgrAppParamGetStringOptParam> options, const char *export_name);
int appmgr_receive_event(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrEvent> event, const char *export_name);
int appmgr_receive_event_num(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUInt32> event_num, const char *export_name);
int appmgr_get_app_state(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrAppState> app_state, SceUInt32 size,
    SceUInt32 build_version, const char *export_name);
int appmgr_get_app_mgr_state(EmuEnvState &emuenv, SceUID thread_id, Ptr<void> state, bool is_system_program,
    const char *export_name);
int appmgr_set_app_mgr_state(EmuEnvState &emuenv, size_t index, SceUInt32 value, const char *export_name);
int appmgr_receive_shell_event_num(EmuEnvState &emuenv, SceUID thread_id);
std::expected<SceUID, SceInt32> appmgr_get_budget_info_id(EmuEnvState &emuenv, SceUID thread_id,
    Ptr<SceKernelBudgetInfo> info, bool is_system_program);
int appmgr_get_current_bgm_state(EmuEnvState &emuenv, SceUID thread_id, AppMgrBgmState *state,
    const char *export_name);
int appmgr_get_running_app_id_list_from_arguments(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceInt32> app_ids,
    SceUInt32 count, Ptr<const SceUInt32> arguments);
int appmgr_launch_app_by_name(EmuEnvState &emuenv, SceUID thread_id, int flags, Ptr<const char> name,
    Ptr<const char> param, const char *export_name);
int appmgr_launch_app_by_name2(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> name,
    Ptr<const char> param, Ptr<const void> option, const char *export_name);
int appmgr_destroy_app_by_name(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> name,
    bool is_system_program, const char *export_name);
int appmgr_set_bgm_proxy_app(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_name,
    int is_system_program, const char *export_name);
int appmgr_set_power_save_mode(EmuEnvState &emuenv, SceInt32 mode, SceInt32 suspend_background_apps);
int appmgr_set_shell_screen_orientation(EmuEnvState &emuenv, SceUID thread_id, int orientation,
    bool is_system_program, const char *export_name);
int appmgr_acquire_bgm_port_with_priority(EmuEnvState &emuenv, SceUID thread_id, int priority,
    const char *export_name);
int appmgr_destroy_other_app_by_pid(EmuEnvState &emuenv, SceUID thread_id, SceUID process_id,
    const char *export_name);
int appmgr_get_app_id_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id);
int appmgr_get_process_id_by_app_id_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    const char *export_name);
int appmgr_get_system_data_file(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 location,
    Ptr<uint8_t> buffer, SceSize size, const char *export_name);
int appmgr_is_pid_shell_and_crashed(EmuEnvState &emuenv, SceUID thread_id, SceUID pid,
    const char *export_name);
int appmgr_release_bgm_port(EmuEnvState &emuenv, SceUID thread_id, const char *export_name);
int appmgr_restore_bgm_setting(EmuEnvState &emuenv, SceUID thread_id, const char *export_name);
int appmgr_restore_display_setting(EmuEnvState &emuenv, SceUID thread_id);
int appmgr_set_bgm_sub_priority(EmuEnvState &emuenv, SceUID thread_id, int enabled, int priority,
    const char *export_name);
bool appmgr_update_display_merge_conf(EmuEnvState &emuenv, SceUInt32 setting, SceUInt32 alpha);
int appmgr_set_infobar_state(EmuEnvState &emuenv, SceUID thread_id, int visibility, int color, int transparency);
int appmgr_app_data_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<char> mount_point,
    const char *export_name);
int appmgr_app_data_mount_by_id(EmuEnvState &emuenv, int mount_id, Ptr<const char> id, Ptr<char> mount_point, const char *export_name);
int appmgr_install_dir_mount(EmuEnvState &emuenv, SceUID thread_id, unsigned int mount_id,
    Ptr<const char> title_id, Ptr<const void> keystone, Ptr<char> mount_point, const char *export_name);
int appmgr_check_rif(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<AppmgrLicenseInfo> info,
    const char *export_name);
int appmgr_game_data_mount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> appPath, Ptr<const char> patchPath,
    Ptr<const char> rifPath, Ptr<const AppmgrDataMountArguments> user_arguments, const char *export_name);
int appmgr_drm_mount(EmuEnvState &emuenv, SceUID thread_id, const SceAppMgrDrmOpenParam *param, bool mount,
    const char *export_name);
SceInt32 appmgr_mms_mount(SceInt32 id, char *mount_point, const char *export_name);
int appmgr_theme_data_mount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> content_id, Ptr<const char> theme_path,
    Ptr<const char> rif_path, Ptr<const AppmgrDataMountArguments> user_arguments, const char *export_name);
int appmgr_trophy_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, SceUID process_id,
    Ptr<char> mount_point, const char *export_name);
int appmgr_trophy_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> title_id,
    Ptr<char> mount_point, const char *export_name);
int appmgr_save_data_add_mount(EmuEnvState &emuenv, SceUID thread_id,
    Ptr<const SceAppMgrSaveDataMountParam> param, const char *export_name);
int appmgr_umount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> mount_point, const char *export_name);
int appmgr_work_dir_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<char> mount_point,
    bool is_system_program, const char *export_name);
int appmgr_work_dir_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> id,
    Ptr<char> mount_point, const char *export_name);
SceInt32 appmgr_safe_memory(EmuEnvState &emuenv, SceUID thread_id, void *buffer, SceSize size, SceOff offset,
    const char *export_name, bool save);
int appmgr_get_status_by_app_id(EmuEnvState &emuenv, SceUID thread_id, int id,
    Ptr<SceAppMgrAppStatus> app_status, const char *export_name);
int appmgr_get_status_by_id(EmuEnvState &emuenv, int id, SceAppMgrAppStatus *app_status, const char *export_name);
int appmgr_get_status_by_name(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_name,
    Ptr<SceAppMgrAppStatus> app_status, const char *export_name);
int appmgr_get_app_param(EmuEnvState &emuenv, SceUID thread_id, Ptr<char> param, const char *export_name);
int appmgr_get_app_param2(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrAppParam> app_param,
    bool is_system_program, const char *export_name);
std::string appmgr_mount_log_string(const MemState &mem, Ptr<const char> input, size_t limit = 256);
bool read_mount_string(const MemState &mem, Ptr<const char> input, size_t max_length, std::string &value);
bool valid_mount_output(const MemState &mem, Ptr<char> output);
bool valid_mount_sfo(EmuEnvState &emuenv, IOState &io, const std::string &mount_point, const char *relative_sfo,
    const std::string &title_id, const char *export_name);
int appmgr_convert_vs0_user_drive_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> source_path, Ptr<char> dest_path, SceSize dest_len);
int appmgr_get_device_info(EmuEnvState &emuenv, const char *device, uint64_t *max_size, uint64_t *free_size);
int appmgr_get_raw_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<char> resolved_path,
    int resolved_path_size, const char *export_name);
int appmgr_get_recommended_screen_orientation(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUInt32> orientation);
int appmgr_get_save_data_info(EmuEnvState &emuenv, SceUID thread_id, const char *export_name);
int appmgr_get_user_dir_path(EmuEnvState &emuenv, SceUID thread_id, int partition_id, Ptr<char> user_dir_path,
    SceSize path_maxlen, const char *export_name);
std::optional<std::string> appmgr_savedata_id(const SfoFile &sfo);
std::optional<std::string> appmgr_addcont_id(const SfoFile &sfo);

int execute_savedata_data_save(EmuEnvState &emuenv, MemState &mem, IOState &io, SceAppUtilSaveDataFileSlot *slot,
    Ptr<SceAppUtilSaveDataDataSaveItem> files, uint32_t file_count, SceAppUtilMountPoint *mount_point,
    SceSize *required_size_kib, const char *export_name);
int execute_savedata_data_remove(EmuEnvState &emuenv, MemState &mem, IOState &io, SceAppUtilSaveDataFileSlot *slot,
    SceAppUtilSaveDataRemoveItem *files, uint32_t file_count, SceAppUtilMountPoint *mount_point, const char *export_name);
SceInt32 execute_savedata_safe_memory(EmuEnvState &emuenv, IOState &io, void *buffer, SceSize size, SceOff offset, const char *export_name, bool save);
std::optional<AppMgrBgmState> get_appmgr_bgm_state(EmuEnvState &emuenv, SceUID pid);

AppMgrLaunchStatus make_appmgr_launch_status(std::string_view name, SceUID source_pid, SceUID pid, SceInt32 app_id,
    AppMgrBudgetType budget_type, const AppMgrLaunchOption *option);
bool write_appmgr_launch_status(MemState &mem, Ptr<void> destination, const AppMgrLaunchStatus &status);
std::optional<AppMgrLaunchOption> read_appmgr_launch_option(MemState &mem, Ptr<const void> option);
bool appmgr_launch_option_supported(const AppMgrLaunchOption &option, bool allow_flags = false);
bool appmgr_is_basic_app_launch(std::string_view path, std::string_view device, std::string_view title_id);
std::optional<AppMgrLaunchAppByPathArgs> read_appmgr_launch_path_args(const MemState &mem, Ptr<const AppMgrLaunchAppByPathArgs> arguments);
std::optional<AppMgrLaunchAppByName2ndStageArgs> read_appmgr_launch_by_name_2nd_stage_args(
    const MemState &mem, Ptr<const AppMgrLaunchAppByName2ndStageArgs> arguments);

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

#include <app/state.h>
#include <config/settings.h>
#include <pfsmgr/functions.h>
#include <util/fs.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct Config;
struct EmuEnvState;
struct RegMgrState;
struct AppLaunchRequest;
class Root;

namespace app {

struct LaunchRuntimeMetrics {
    bool tracking_started = false;
    std::chrono::steady_clock::time_point last_fps_time{};
};

struct RunningAppIdentity {
    std::string title_id;
    std::string title_name;
    std::int32_t process_id = 0;
};

struct FirmwareState {
    bool preinstalled_package = false;
    bool main_firmware = false;
    bool font_package = false;
};

struct AdhocAddressOption {
    std::string label;
    std::string subnet_mask;
};

struct SettingsCommitResult {
    bool affected_running_game = false;
    bool runtime_settings_applied = false;
    bool active_source_is_custom = false;
    bool custom_config_created = false;
    std::vector<config::RestartRequiredSetting> restart_required_settings;
};

bool init_paths(Root &root_paths);
void recover_savedata_open_psid(const fs::path &vita_fs_path);
pfsmgr::OpenPsId get_savedata_open_psid(const fs::path &vita_fs_path);
pfsmgr::SavedataIdentity get_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr);
bool import_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr, const pfsmgr::SavedataIdentity &identity);
bool reset_account_id(RegMgrState &regmgr);
bool reset_savedata_open_psid(const fs::path &vita_fs_path);
bool reset_console_id(const fs::path &vita_fs_path, int product_code, uint16_t product_sub_code);
bool init(EmuEnvState &state, Config &cfg, const Root &root_paths);
void init_vita_fs_services(EmuEnvState &emuenv);
RunningAppIdentity get_running_app_identity(EmuEnvState &emuenv);
void shutdown_app_runtime(EmuEnvState &state, bool preserve_renderer = false);
void reset_app_state(EmuEnvState &state, bool update_discord_presence = true);
bool late_init(EmuEnvState &state);
void apply_renderer_config(EmuEnvState &emuenv);
void apply_runtime_settings(EmuEnvState &emuenv);
SettingsCommitResult commit_settings(EmuEnvState &emuenv, const Config &desired_cfg, const std::string &scope_app_path = {});
SettingsCommitResult delete_custom_settings(EmuEnvState &emuenv, const std::string &scope_app_path);
void set_current_config(EmuEnvState &emuenv, const std::string &app_path);
void destroy(EmuEnvState &emuenv);

bool init_apps_list(EmuEnvState &emuenv);
bool scan_apps(EmuEnvState &emuenv);
bool update_firmware_apps(EmuEnvState &emuenv, std::vector<std::string> &added_paths);
bool load_cached_apps(EmuEnvState &emuenv);
void save_apps_cache(EmuEnvState &emuenv);
AppEntry read_app_info(EmuEnvState &emuenv, const std::string &title_id);
void update_app(EmuEnvState &emuenv, const AppEntry &app);
void load_app_times(EmuEnvState &emuenv);
void continue_app_session(EmuEnvState &emuenv, const std::string &app_path);
bool is_game_app_path(const std::string &app_path);
void update_last_time_app_used(EmuEnvState &emuenv, const std::string &app_path,
    std::string title_id = {}, std::string title_name = {});
void update_app_time_used(EmuEnvState &emuenv, const std::string &app_path);
bool reset_last_time_app_used(EmuEnvState &emuenv, const std::string &app_path);
bool delete_app(EmuEnvState &emuenv, const std::string &app_path, bool keep_savedata = false);
std::vector<AppEntry> get_apps(const EmuEnvState &emuenv);
std::optional<AppEntry> get_app(const EmuEnvState &emuenv, const std::string &app_path);
void sort_apps(EmuEnvState &emuenv, const std::function<bool(const AppEntry &, const AppEntry &)> &compare);
std::map<std::string, AppTime> get_user_app_times(const EmuEnvState &emuenv);
int get_supported_memory_mapping_mask(const EmuEnvState &emuenv, int gpu_idx = -1);
void ensure_camera_defaults(Config &cfg);
std::vector<std::string> get_available_camera_names();
std::vector<AdhocAddressOption> get_available_adhoc_address_options();

bool set_app_info(EmuEnvState &emuenv, const std::string &app_path);
void reset_controller_binding(EmuEnvState &emuenv);
void reset_perf_metrics(EmuEnvState &emuenv);
void sync_perf_overlay_config(EmuEnvState &emuenv);
FirmwareState get_firmware_state(const EmuEnvState &emuenv);
bool has_firmware_installed(const EmuEnvState &emuenv);
bool ensure_current_user(EmuEnvState &emuenv);
bool switch_emulator_path(EmuEnvState &emuenv, const fs::path &vita_fs_path);
bool setup_game_launch(EmuEnvState &emuenv, const std::string &app_path, bool update_last_time_used = true);
void prepare_game_launch_overlay(EmuEnvState &emuenv);
bool update_runtime_metrics(EmuEnvState &emuenv, LaunchRuntimeMetrics &metrics);
void abort_game_launch(EmuEnvState &emuenv);
void request_in_process_launch(EmuEnvState &emuenv, AppLaunchRequest request);

void load_users(EmuEnvState &emuenv);
void save_user(EmuEnvState &emuenv, const std::string &user_id);
std::string create_user(EmuEnvState &emuenv, const std::string &name);
bool delete_user(EmuEnvState &emuenv, const std::string &user_id);
std::string create_user(EmuEnvState &emuenv, User user);
bool activate_user(EmuEnvState &emuenv, const std::string &user_id);

} // namespace app

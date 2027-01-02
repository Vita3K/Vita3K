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

#include <appmgr/types.h>

#include <io/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/state.h>
#include <net/state.h>
#include <np/state.h>
#include <packages/sfo.h>
#include <util/self_eboot_param.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct IOState;
struct NetCtlState;
struct NetState;
struct ThreadState;

struct ProcessIoContext {
    ThreadStateRef thread;
    IOState *io;
};

struct AppMgrShellStringParam {
    std::string_view value;
    size_t minimum_size;
};

struct AppMgrBgm {
    bool acquire(int32_t pid, int32_t priority) {
        const std::lock_guard lock(mutex);
        if (active_process >= 0 && active_process != pid)
            return false;
        auto &process = processes[pid];
        process.priority = priority;
        process.last_priority = priority;
        process.suspended = false;
        active_process = pid;
        return true;
    }

    bool restore(int32_t pid) {
        const std::lock_guard lock(mutex);
        if (active_process >= 0 && active_process != pid)
            return false;
        auto &process = processes[pid];
        process.priority = process.last_priority;
        process.suspended = false;
        active_process = pid;
        return true;
    }

    bool suspend(int32_t pid) {
        const std::lock_guard lock(mutex);
        const auto it = processes.find(pid);
        if (it == processes.end() || active_process != pid)
            return false;
        it->second.suspended = true;
        active_process = -1;
        return true;
    }

    bool resume(int32_t pid) {
        const std::lock_guard lock(mutex);
        const auto it = processes.find(pid);
        if (it == processes.end() || !it->second.suspended)
            return false;
        it->second.suspended = false;
        active_process = pid;
        return true;
    }

    void release(int32_t pid) {
        const std::lock_guard lock(mutex);
        const auto it = processes.find(pid);
        if (it == processes.end())
            return;
        if (active_process == pid)
            active_process = -1;
        it->second.priority = 0;
        it->second.suspended = false;
    }

    void set_sub_priority(int32_t pid, bool enabled, int32_t priority) {
        const std::lock_guard lock(mutex);
        auto &process = processes[pid];
        process.sub_priority_enabled = enabled;
        process.sub_priority = priority;
    }

    AppMgrBgmState state(int32_t pid) {
        const std::lock_guard lock(mutex);
        const auto it = processes.find(pid);
        if (active_process != pid || it == processes.end())
            return { -1, 0xffff, 0xffff, -1, {} };
        const auto &process = it->second;
        const int32_t sub_priority = process.sub_priority_enabled ? process.sub_priority : 0;
        return { pid, std::max(process.priority, sub_priority), sub_priority, -1, {} };
    }

private:
    struct ProcessState {
        int32_t priority = 0;
        int32_t last_priority = 0;
        int32_t sub_priority = 0;
        bool sub_priority_enabled = false;
        bool suspended = false;
    };
    std::mutex mutex;
    int32_t active_process = -1;
    std::unordered_map<int32_t, ProcessState> processes;
};

struct ProcessNetworkContext {
    ThreadStateRef thread;
    NetState *net;
    NetCtlState *netctl;
};

struct SecondaryAppUtilState {
    std::mutex mutex;
    IOState *io = nullptr;
    bool initialized = false;
    uint32_t savedata_callback = 0;
    uint32_t savedata_callback_arg = 0;
    uint32_t savedata_root_mount_count = 0;
};

struct AppMgrEvents {
    // Each session starts with the launch parameter queued, even when it is empty.
    std::atomic_uint32_t launch_param_pending{ 1 };

    SceUInt32 pending_count() const;
    void queue_launch_param();
    bool consume_launch_param();
};

struct AppMgrLaunchAppByPathArgs {
    Ptr<const char> param;
    SceUInt32 process_attr;
    Ptr<const void> option;
    SceUInt32 reserved[5];
};

static_assert(sizeof(AppMgrLaunchAppByPathArgs) == 32);
static_assert(offsetof(AppMgrLaunchAppByPathArgs, process_attr) == 4);
static_assert(offsetof(AppMgrLaunchAppByPathArgs, option) == 8);

struct AppMgrLaunchAppByName2ndStageArgs {
    SceUInt32 process_attr;
    Ptr<const void> option;
    SceUInt32 reserved[2];
};

static_assert(sizeof(AppMgrLaunchAppByName2ndStageArgs) == 16);

enum class AppMgrBudgetType : SceUInt8 {
    mini = 0,
    game = 1,
    system = 2
};

struct AppMgrLaunchStatus {
    SceUID launch_source_process_id;
    SceUInt32 launch_mode;
    SceUInt32 protection_mode;
    char app_name[32];
    SceUInt32 param_delivery_handled;
    SceInt32 app_id;
    SceUID process_id;
    SceUInt32 activated;
    SceUInt32 process_run_requested;
    SceUInt32 network_disconnection_warning;
    SceInt32 launch_source_app_id;
    AppMgrInfobarState infobar;
    SceUInt32 launch_argument_marker;
    char bgm_proxy_app_name[32];
    SceUInt8 launch_origin;
    SceUInt8 budget_type;
    SceUInt8 padding[2];
    SceUInt32 process_attr;
    SceInt32 system_orientation;
    SceUInt32 recommended_orientation_activated;
};

static_assert(sizeof(AppMgrLaunchStatus) == 128);
static_assert(offsetof(AppMgrLaunchStatus, app_id) == 48);
static_assert(offsetof(AppMgrLaunchStatus, launch_origin) == 112);

struct SecondaryAppStatus {
    AppMgrLaunchStatus status;
};

struct ProcessTitleInfo {
    std::string title_id;
    std::string title_name;
};

struct PendingShellLaunch {
    enum class Kind {
        app_name,
        uri
    };

    SceUID app_id = 0;
    Kind kind = Kind::uri;
    std::string target;
    std::string launch_param;
    bool has_launch_param = false;
    CallbackPtr launch_callback;
    AppMgrLaunchStatus status{};
    SceUInt32 eviction_threshold_class = 0;
    SceUInt32 resume_creator_on_launch_failure = 0;
};

inline constexpr size_t MAX_UNLOADED_APP_STATUS_COUNT = 19;
inline constexpr SceUInt32 MAX_SHELL_NOTIFICATION_COUNT = 4;
inline constexpr SceUInt32 APPMGR_PROCESS_ATTR_MASK = 0x7;

struct AppMgrNotificationQueue {
    std::array<SceAppMgrNotificationRequest, MAX_SHELL_NOTIFICATION_COUNT> buffer{};
    SceUInt32 count = 0;
    SceUInt32 write_index = 0;
    SceUInt32 capacity = MAX_SHELL_NOTIFICATION_COUNT;
    std::mutex mutex;
    std::condition_variable write_slots_available;
};

struct SecondaryProcessLoadExec {
    SceUID app_id = 0;
    SceUID initial_app_id = 0;
    bool activated = false;
    bool ux0_app = false;
    bool pd0_app = false;
    bool firmware_app = false;
    bool redirect_stdio = false;
    std::string user_id;
    SceUInt32 process_attr = 0;
    SceUInt32 launch_mode = 0;
    std::string app_path;
    std::string relative_self_path;
    std::string title_id;
    std::string user_name;
    std::string launch_param;
    std::vector<std::string> arguments;
    AppMgrLaunchStatus launch_status{};
};

struct AppMgrPendingParam {
    std::string param;
    std::string source_app_name;
};

struct SecondaryProcess {
    enum class State {
        created,
        starting,
        start_failed,
        started
    };

    MemState mem;
    IOState io{};
    NetState net;
    NetCtlState netctl;
    SceUID pid = 0;
    SceUID app_id = 0;
    SceUID initial_app_id = 0;
    SceUID main_thread_id = 0;
    SceUID main_module_id = 0;
    State state = State::created;
    bool preloads_started = false;
    bool budget_type_resolved = false;
    bool activated = false;
    bool suspended = false;
    bool launch_param_read = false;
    std::deque<std::string> pending_launch_params;
    std::deque<AppMgrPendingParam> pending_app_params;
    std::vector<std::string> arguments;
    std::vector<CallbackPtr> launch_callbacks;
    std::string launch_param;
    std::vector<ThreadStateRef> suspended_threads;
    AppMgrLaunchStatus launch_status{};
    std::string path;
    std::string title_id;
    std::string title_name;
    std::optional<SfoFile> sfo;
    std::optional<SceSelfEbootParam> self_eboot_param;
    std::optional<SecondaryProcessLoadExec> pending_load_exec;
    std::unordered_set<SceUInt32> sysmodules_loading;
    SecondaryAppUtilState apputil;
    NpTrophyState trophy_state;
    AppMgrEvents events;

    ~SecondaryProcess();
};

struct AppMgrProcesses {
    std::mutex mutex;
    std::mutex activation_mutex;
    std::mutex launch_mutex;
    std::vector<std::unique_ptr<SecondaryProcess>> processes;
    std::deque<PendingShellLaunch> pending_shell_launches;
    std::array<SceUInt32, 32> app_mgr_state{};
    std::deque<SceAppMgrShellEvent> shell_events;
    AppMgrNotificationQueue shell_notifications;
    std::deque<SecondaryAppStatus> unloaded_apps;
    std::deque<SceUID> pending_destroy_app_ids;
    size_t reserved_shell_events = 0;
    SceUInt32 app_generation = 0;
    SceInt32 primary_system_orientation = 0;
    SceInt32 power_save_mode = 0;
    SceInt32 power_save_suspend_background_apps = 0;
};

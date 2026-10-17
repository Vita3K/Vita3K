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

#include "../../modules/SceNpDrm/SceNpDrm.h"
#include "../../modules/SceRtc/SceRtc.h"
#include "../../modules/SceSblPostSsMgr/SceSblPostSsMgrForDriver.h"

#include <appmgr/functions.h>

#include <app/functions.h>
#include <boost/describe/enum.hpp>

#include <config/config.h>
#include <config/state.h>
#include <cpu/state.h>
#include <display/guest_frame.h>
#include <display/process_frames.h>
#include <display/types.h>
#include <emuenv/state.h>
#include <gxm/functions.h>
#include <gxm/state.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/safe_memory.h>
#include <io/vfs.h>
#include <kernel/callback.h>
#include <kernel/load_self.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <modules/module_parent.h>
#include <ngs/state.h>
#include <np/functions.h>
#include <packages/authmgr.h>
#include <packages/license.h>
#include <packages/sce_types.h>
#include <packages/sfo.h>
#include <renderer/state.h>
#include <util/bytes.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <vfs/mounts.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace jpeg {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace videodec {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace npdrm_package {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace sce_touch {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace sce_sbl_update_mgr {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace sce_kernel_suspend {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

void appmgr_release_process_state(EmuEnvState &emuenv, MemState &mem) {
    ngs::release_process_state(emuenv.ngs, mem);
    release_shared_fb_process_state(emuenv, mem);
    jpeg::release_process_state(emuenv.kernel.obj_store, mem);
    videodec::release_process_state(emuenv.kernel.obj_store, mem);
    npdrm_package::release_process_state(emuenv.kernel.obj_store, mem);
    sce_touch::release_process_state(emuenv.kernel.obj_store, mem);
    sce_sbl_update_mgr::release_process_state(emuenv.kernel.obj_store, mem);
    sce_kernel_suspend::release_process_state(emuenv.kernel.obj_store, mem);
}

SecondaryProcess::~SecondaryProcess() {
    LOG_INFO("SecondaryProcess destroy deinit started for process {}", pid);
    suspended_threads.clear();
    netctl.deinit();
    net.deinit();
    io_deinit(io);
    vfs::clear_all_mounts(io, pid);
    deinit(trophy_state);
    if (mem.memory)
        deinit_mem(mem);
}

SceUInt32 AppMgrEvents::pending_count() const {
    return launch_param_pending.load();
}

void AppMgrEvents::queue_launch_param() {
    launch_param_pending.fetch_add(1);
}

bool AppMgrEvents::consume_launch_param() {
    SceUInt32 pending = launch_param_pending.load();
    while (pending != 0) {
        if (launch_param_pending.compare_exchange_weak(pending, pending - 1))
            return true;
    }
    return false;
}

int appmgr_overwrite_launch_param_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, Ptr<const char> param) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_NOT_SHELL);
    std::string launch_param;
    constexpr size_t max_launch_param_length = 1023;
    if (!read_mount_string(thread->cpu->mem, param, max_launch_param_length, launch_param)) {
        LOG_ERROR("OverwriteLaunchParamForShell received an invalid or oversized launch parameter");
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [app_id](const auto &process) { return app_id != 0 && process->app_id == app_id; });
    if (it == processes->processes.end()) {
        const auto pending = std::find_if(processes->pending_shell_launches.begin(), processes->pending_shell_launches.end(),
            [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
        if (pending == processes->pending_shell_launches.end())
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        pending->launch_param = std::move(launch_param);
        pending->has_launch_param = true;
        return 0;
    }
    if ((*it)->state != SecondaryProcess::State::created)
        return static_cast<int>(SCE_APPMGR_ERROR_STATE);
    (*it)->launch_param = launch_param;
    if ((*it)->arguments.empty())
        (*it)->arguments.push_back(std::move(launch_param));
    else
        (*it)->arguments.front() = std::move(launch_param);
    return 0;
}

int appmgr_set_app_mgr_state(EmuEnvState &emuenv, size_t index, SceUInt32 value, const char *export_name) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (index >= processes->app_mgr_state.size())
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const std::lock_guard lock(processes->mutex);
    processes->app_mgr_state[index] = value;
    return 0;
}

int appmgr_receive_shell_event_num(EmuEnvState &emuenv, SceUID thread_id) {
    constexpr const char *export_name = "ReceiveShellEventNum";
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot count Shell events without AppMgr process state");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const std::lock_guard lock(processes->mutex);
    return static_cast<int>(processes->shell_events.size());
}

static int appmgr_enqueue_named_launch(EmuEnvState &emuenv, SceUID thread_id, std::string app_name,
    std::string launch_param, bool has_launch_param, SceUInt32 launch_mode, SceInt32 creator_app_id,
    SceUInt32 eviction_threshold_class, SceUInt32 resume_creator_on_launch_failure, bool shell_only,
    CallbackPtr launch_callback, const char *export_name);

int appmgr_launch_app_by_name(EmuEnvState &emuenv, SceUID thread_id, int flags, Ptr<const char> name,
    Ptr<const char> param, const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    MemState &mem = thread->cpu->mem;
    constexpr size_t max_param_length = 1023;
    LOG_INFO("{} arguments: name='{}', param='{}'", export_name,
        appmgr_mount_log_string(mem, name, 31), appmgr_mount_log_string(mem, param, max_param_length));
    std::string app_name;
    if (!read_mount_string(mem, name, 31, app_name) || app_name.empty()
        || !std::ranges::all_of(app_name, [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
           })) {
        LOG_ERROR("{} received an invalid application name", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    std::string launch_param;
    if (param && !read_mount_string(mem, param, max_param_length, launch_param)) {
        LOG_ERROR("{} received an invalid or oversized launch parameter", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    LOG_INFO("{} queuing Shell-resolved launch for '{}' with parameter '{}' and flags {}", export_name,
        app_name, launch_param, log_hex(flags));
    const int result = appmgr_enqueue_named_launch(emuenv, thread_id, std::move(app_name), std::move(launch_param),
        static_cast<bool>(param), static_cast<SceUInt32>(flags), -1, 0, 0, false, {}, export_name);
    return result < 0 ? result : 0;
}

static void appmgr_notify_launch_callback(EmuEnvState &emuenv, const CallbackPtr &callback,
    SceUID process_id, const char *export_name) {
    if (!callback)
        return;
    const auto callback_owner = emuenv.kernel.get_thread(callback->thread_id);
    if (!callback_owner || !callback_owner->cpu) {
        LOG_ERROR("{} could not resolve callback owner {} for process {}", export_name, callback->thread_id, process_id);
        return;
    }
    LOG_INFO("{} notifying launch callback from thread {} with process {}", export_name, callback->thread_id, process_id);
    callback_owner->notify_callback(*callback, process_id, SCE_UID_INVALID_UID);
}

static void appmgr_notify_launch_callbacks(EmuEnvState &emuenv, std::vector<CallbackPtr> callbacks,
    SceUID process_id, const char *export_name) {
    for (const auto &callback : callbacks)
        appmgr_notify_launch_callback(emuenv, callback, process_id, export_name);
}

int appmgr_launch_app_by_name2(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> name,
    Ptr<const char> param, Ptr<const void> option, const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    MemState &mem = thread->cpu->mem;
    constexpr size_t max_param_length = 1023;
    LOG_INFO("{} arguments: name='{}', param='{}', option={}", export_name,
        appmgr_mount_log_string(mem, name, 31), appmgr_mount_log_string(mem, param, max_param_length), log_hex(option.address()));
    std::string app_name;
    if (!read_mount_string(mem, name, 31, app_name) || app_name.empty()
        || !std::ranges::all_of(app_name, [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
           })) {
        LOG_ERROR("{} received an invalid application name", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    std::string launch_param;
    if (param && !read_mount_string(mem, param, max_param_length, launch_param)) {
        LOG_ERROR("{} received an invalid or oversized launch parameter", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    SceUInt32 launch_mode = 0;
    SceInt32 creator_app_id = -1;
    CallbackPtr launch_callback;
    ThreadStatePtr launch_callback_owner;
    if (option) {
        AppMgrLaunchAppByNameOption launch_option{};
        const GuestMemoryRange range{ option.address(), sizeof(launch_option) };
        const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
        if (!pin) {
            LOG_ERROR("{} received an invalid option block at {}", export_name, log_hex(option.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        auto *option_bytes = reinterpret_cast<uint8_t *>(&launch_option);
        for (size_t i = 0; i < sizeof(launch_option); ++i)
            option_bytes[i] = *Ptr<const uint8_t>(option.address() + static_cast<Address>(i)).get(mem);
        unpin_guest_memory(mem, pin);
        if (launch_option.reserved != 0
            || std::ranges::any_of(launch_option.reserved_tail, [](int8_t byte) { return byte != 0; }))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
        LOG_INFO("{} parsed launch option for '{}': size={}, mode={}, launch_callback_id={}, param_callback_id={}",
            export_name, app_name, launch_option.size, log_hex(launch_option.launch_mode),
            launch_option.launch_callback_id, launch_option.param_callback_id);
        if (launch_option.launch_callback_id > 0) {
            launch_callback = emuenv.kernel.objects.find<Callback>(launch_option.launch_callback_id);
            launch_callback_owner = launch_callback ? emuenv.kernel.get_thread(launch_callback->thread_id) : nullptr;
            if (!launch_callback_owner || !launch_callback_owner->cpu || &launch_callback_owner->cpu->mem != &mem) {
                LOG_ERROR("{} received a launch callback that does not belong to the calling process", export_name);
                return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
            }
        }
        if (launch_option.param_callback_id != 0
            || ((launch_option.launch_mode & 0x840000) != 0 && launch_option.creator_app_id != 0)
            || launch_option.eviction_threshold_class != 0 || launch_option.resume_creator_on_launch_failure != 0) {
            LOG_ERROR("{} requested launch options that Path4 cannot represent", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }
        launch_mode = launch_option.launch_mode;
        creator_app_id = launch_option.creator_app_id;
    }
    LOG_INFO("{} queuing Shell-resolved launch for '{}' with parameter '{}'", export_name, app_name, launch_param);
    const int result = appmgr_enqueue_named_launch(emuenv, thread_id, std::move(app_name), std::move(launch_param),
        static_cast<bool>(param), launch_mode, creator_app_id, 0, 0, false, std::move(launch_callback), export_name);
    return result < 0 ? result : 0;
}

int appmgr_peek_launch_param_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, Ptr<char> output) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_NOT_SHELL);
    if (!output)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    std::string launch_param;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &process) { return app_id != 0 && process->app_id == app_id; });
        if (it != processes->processes.end()) {
            launch_param = (*it)->pending_launch_params.empty()
                ? (*it)->launch_param
                : (*it)->pending_launch_params.front();
        } else {
            const auto pending = std::find_if(processes->pending_shell_launches.begin(), processes->pending_shell_launches.end(),
                [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
            if (pending == processes->pending_shell_launches.end())
                return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
            launch_param = pending->launch_param;
        }
    }
    if (!write_guest_memory(thread->cpu->mem, output.address(), launch_param.c_str(), static_cast<uint32_t>(launch_param.size() + 1))) {
        LOG_ERROR("PeekLaunchParamForShell received an invalid output buffer at {}", log_hex(output.address()));
        return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    return 0;
}

bool is_shell_caller(EmuEnvState &emuenv, SceUID thread_id) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return false;
    const auto identity = emuenv.kernel.get_process_identity(thread->cpu->mem);
    return identity && identity->app_path == "vs0:vsh/shell";
}

static bool uses_shell_builtin_app_params(EmuEnvState &emuenv, SceUID thread_id, SceUID pid) {
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    const auto caller = emuenv.kernel.get_thread_process_id(thread_id);
    return primary && caller && primary->is_shell() && *caller == primary->pid
        && (pid == 0 || pid == primary->pid) && emuenv.sfo_handle.header.magic != 0x46535000;
}

static int get_process_sfo(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, SfoFile &sfo) {
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!pid)
        pid = *caller_pid;
    if (pid != *caller_pid && !is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_PERMISSION);
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    if (primary && primary->pid == pid) {
        if (emuenv.sfo_handle.header.magic != 0x46535000) {
            LOG_ERROR("No valid application SFO for process {}", pid);
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID);
        }
        sfo = emuenv.sfo_handle;
        return 0;
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot resolve application parameters without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->pid != pid || !process->app_id)
            continue;
        if (!process->sfo) {
            LOG_ERROR("No valid application SFO for secondary process {}", pid);
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID);
        }
        sfo = *process->sfo;
        return 0;
    }
    return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
}

SecondaryAppStatus make_secondary_app_status(const SecondaryProcess &process) {
    auto status = process.launch_status;
    status.activated = process.activated;
    status.process_run_requested = process.state == SecondaryProcess::State::started && !process.suspended;
    return { status };
}

static int suspend_secondary_process_threads(EmuEnvState &emuenv, SecondaryProcess &process) {
    SceUID display_queue_thread = 0;
    {
        const std::lock_guard lock(emuenv.gxm.process_states_mutex);
        const auto gxm_state = emuenv.gxm.process_states.find(&process.mem);
        if (gxm_state != emuenv.gxm.process_states.end())
            display_queue_thread = gxm_state->second->display_queue_thread;
    }

    std::vector<ThreadStatePtr> threads;
    {
        const std::lock_guard lock(emuenv.kernel.mutex);
        try {
            threads.reserve(emuenv.kernel.threads.size());
            for (const auto &[_, thread] : emuenv.kernel.threads) {
                if (&thread->cpu->mem == &process.mem)
                    threads.push_back(thread);
            }
        } catch (const std::bad_alloc &) {
            LOG_ERROR("Could not allocate thread list while suspending app '{}'", process.title_id);
            return SCE_KERNEL_ERROR_NO_MEMORY;
        }
    }
    if (threads.empty()) {
        LOG_ERROR("Cannot suspend app '{}': it has no registered threads", process.title_id);
        return SCE_KERNEL_ERROR_ERROR;
    }

    std::vector<ThreadStatePtr> suspended;
    try {
        suspended.reserve(threads.size());
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Could not allocate suspend state for app '{}'", process.title_id);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    for (const auto &thread : threads) {
        if (thread->id == display_queue_thread) {
            LOG_DEBUG("Leaving GXM display queue thread {} runnable while suspending app '{}'", thread->id, process.title_id);
            continue;
        }
        const int result = thread->vm_suspend();
        if (result == SCE_KERNEL_ERROR_DORMANT)
            continue;
        if (result < 0) {
            for (auto it = suspended.rbegin(); it != suspended.rend(); ++it) {
                const int resume_result = (*it)->vm_resume();
                if (resume_result < 0 && resume_result != SCE_KERNEL_ERROR_DORMANT)
                    LOG_ERROR("Could not roll back suspension of thread {} for app '{}': {}",
                        (*it)->id, process.title_id, log_hex(resume_result));
            }
            LOG_ERROR("Could not suspend thread {} for app '{}': {}", thread->id, process.title_id, log_hex(result));
            return result;
        }
        suspended.push_back(thread);
    }
    process.suspended_threads = std::move(suspended);
    process.suspended = true;
    return 0;
}

static bool resolve_appmgr_bgm_proxy(EmuEnvState &emuenv, AppMgrBgmState &state) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot resolve BGM proxy without AppMgr process state");
        return false;
    }

    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    const SceUID initial_owner_pid = state.bgmOutPortOwner;
    SceUID owner_pid = initial_owner_pid;
    SceInt32 owner_app_id = -1;
    SceInt32 initial_app_id = -1;
    const std::lock_guard lock(processes->mutex);

    for (size_t hop = 0; hop < 20; ++hop) {
        const auto owner = std::find_if(processes->processes.begin(), processes->processes.end(),
            [owner_pid](const auto &process) { return process->pid == owner_pid; });
        if (owner == processes->processes.end())
            break;

        if (owner_app_id < 0)
            owner_app_id = (*owner)->app_id;
        if (hop == 0)
            initial_app_id = owner_app_id;

        const char *proxy_name = (*owner)->launch_status.bgm_proxy_app_name;
        const auto proxy_name_end = std::find(proxy_name, proxy_name + sizeof((*owner)->launch_status.bgm_proxy_app_name), '\0');
        const std::string_view proxy_name_view(proxy_name, static_cast<size_t>(proxy_name_end - proxy_name));
        if (proxy_name_view.empty())
            break;

        if (primary && primary->pid != owner_pid && emuenv.io.title_id == proxy_name_view) {
            owner_pid = primary->pid;
            owner_app_id = -1;
            break;
        }

        const auto proxy = std::find_if(processes->processes.begin(), processes->processes.end(),
            [proxy_name_view](const auto &process) {
                return process->app_id && process->title_id == proxy_name_view;
            });
        if (proxy == processes->processes.end())
            break;

        owner_pid = (*proxy)->pid;
        owner_app_id = (*proxy)->app_id;
        if (owner_pid == initial_owner_pid || hop == 19) {
            owner_pid = initial_owner_pid;
            owner_app_id = initial_app_id;
            break;
        }
    }

    state.bgmOutPortOwner = owner_pid;
    state.appId = owner_app_id;
    if (owner_pid != initial_owner_pid)
        LOG_DEBUG("Resolved BGM proxy for process {} to process {} (app {})", initial_owner_pid, owner_pid, owner_app_id);
    return true;
}

std::optional<AppMgrBgmState> get_appmgr_bgm_state(EmuEnvState &emuenv, SceUID pid) {
    auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
    if (!bgm)
        return std::nullopt;
    AppMgrBgmState state = bgm->state(pid);
    if (state.bgmOutPortOwner >= 0 && !resolve_appmgr_bgm_proxy(emuenv, state))
        return std::nullopt;
    return state;
}

std::string appmgr_mount_log_string(const MemState &mem, Ptr<const char> input, size_t limit) {
    if (!input)
        return "<null>";

    std::string result;
    for (size_t i = 0; i < limit; ++i) {
        if (i > std::numeric_limits<Address>::max() - input.address())
            return result + "<invalid>";
        const Ptr<const char> current(input.address() + static_cast<Address>(i));
        if (!current.valid(mem))
            return result + "<invalid>";
        const unsigned char ch = *current.get(mem);
        if (ch == 0)
            return result;
        result += ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?';
    }
    return result + "<truncated>";
}

bool read_mount_string(const MemState &mem, Ptr<const char> input, size_t max_length, std::string &value) {
    value.clear();
    if (!input)
        return false;
    for (size_t i = 0; i <= max_length; ++i) {
        if (i > std::numeric_limits<Address>::max() - input.address())
            return false;
        const Ptr<const char> current(input.address() + static_cast<Address>(i));
        if (!current.valid(mem))
            return false;
        const char ch = *current.get(mem);
        if (ch == '\0')
            return true;
        if (i == max_length)
            return false;
        value.push_back(ch);
    }
    return false;
}

bool valid_mount_output(const MemState &mem, Ptr<char> output) {
    if (!output || output.address() > std::numeric_limits<Address>::max() - 15)
        return false;
    for (Address i = 0; i < 16; ++i) {
        if (!Ptr<char>(output.address() + i).valid(mem))
            return false;
    }
    return true;
}

bool valid_mount_sfo(EmuEnvState &emuenv, IOState &io, const std::string &mount_point, const char *relative_sfo,
    const std::string &title_id, const char *export_name) {
    const std::string sfo_path = mount_point + relative_sfo;
    SceIoStat stat{};
    if (stat_file(io, sfo_path.c_str(), &stat, emuenv.vita_fs_path, export_name) < 0
        || !(stat.st_mode & SCE_S_IFREG) || stat.st_size <= 0 || stat.st_size > 32768)
        return false;

    const SceUID fd = open_file(io, sfo_path.c_str(), SCE_O_RDONLY, 0, emuenv.vita_fs_path, export_name);
    if (fd < 0)
        return false;
    vfs::FileBuffer buffer(static_cast<size_t>(stat.st_size));
    const int bytes_read = read_file(buffer.data(), io, fd, static_cast<SceSize>(buffer.size()), export_name);
    close_file(io, fd, export_name);
    sfo::SfoAppInfo info;
    return bytes_read == static_cast<int>(buffer.size())
        && sfo::get_param_info(info, buffer, emuenv.cfg.sys_lang) && info.app_title_id == title_id;
}

int appmgr_convert_vs0_user_drive_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> source_path, Ptr<char> dest_path, SceSize dest_len) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    constexpr SceSize max_path = 0x124;
    std::array<char, max_path> path{};
    if (source_path) {
        const int length = strncpy_from_guest(mem, path.data(), source_path.address(), max_path);
        if (length < 0)
            return static_cast<int>(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        if (length == static_cast<int>(max_path))
            return static_cast<int>(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (!dest_path)
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER);

    const SceSize capacity = std::min(dest_len, max_path);
    std::array<char, max_path> output{};
    SceInt32 result = SCE_APPMGR_ERROR_INVALID_PARAMETER;
    if (source_path && capacity >= 0x40) {
        const std::string_view source(path.data());
        source.copy(output.data(), capacity);
        if (source.starts_with("vs0:sys/external") || source.starts_with("vs0:/sys/external") || source.starts_with("vs0:data/external") || source.starts_with("vs0:/data/external"))
            output[capacity - 1] = 0;
        result = output[capacity - 1] ? SCE_APPMGR_ERROR_INVALID_PARAMETER : 0;
    }
    const SceSize length = std::min<SceSize>(strnlen(output.data(), max_path) + 1, max_path);
    if (!copy_to_guest(mem, dest_path.address(), output.data(), length))
        return static_cast<int>(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

int appmgr_get_device_info(EmuEnvState &emuenv, const char *device_name, uint64_t *max_size, uint64_t *free_size) {
    if (!device_name || !max_size || !free_size)
        return static_cast<int>(SCE_ERROR_ERRNO_EINVAL);
    const auto device = device::get_device(device_name);
    if (device == VitaIoDevice::_INVALID) {
        LOG_ERROR("Cannot find device for path: {}", device_name);
        return static_cast<int>(SCE_ERROR_ERRNO_ENOENT);
    }
    const fs::path dev_path = boost::describe::enum_to_string(device, "");
    const fs::path path = emuenv.vita_fs_path / dev_path;
    const fs::space_info space = fs::space(path);
    *free_size = space.available;
    *max_size = space.capacity;
    return 0;
}

int appmgr_get_raw_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<char> resolved_path,
    int resolved_path_size, const char *export_name) {
    if (resolved_path_size <= 0)
        return static_cast<int>(SCE_ERROR_ERRNO_EINVAL);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    const SceUInt32 output_size = std::min(static_cast<SceUInt32>(resolved_path_size), 292u);
    return resolve_overlay_path_guest(*context->io, context->thread->cpu->mem, path, resolved_path, output_size, 0, 0, 0xFF,
        emuenv.vita_fs_path, export_name);
}

int appmgr_get_recommended_screen_orientation(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUInt32> orientation) {
    if (!orientation)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceUInt32 landscape = 1;
    return write_guest_memory(caller->cpu->mem, orientation.address(), &landscape, sizeof(landscape))
        ? 0
        : static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
}

int appmgr_get_save_data_info(EmuEnvState &emuenv, SceUID thread_id, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    if (context->io->title_id.empty())
        return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
    return 0;
}

int appmgr_get_user_dir_path(EmuEnvState &emuenv, SceUID thread_id, int partition_id, Ptr<char> user_dir_path,
    SceSize path_maxlen, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    if (path_maxlen && !user_dir_path)
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto partition = partition_id == 1 ? "ur0:" : "ux0:";
    const std::string path = fmt::format("{}user/{}{}", partition, emuenv.io.user_id, '\0');
    const size_t bytes_to_write = std::min<size_t>(path.size(), path_maxlen);
    if (bytes_to_write && !write_guest_memory(context->thread->cpu->mem, user_dir_path.address(), path.data(), static_cast<uint32_t>(bytes_to_write)))
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    return 0;
}

std::optional<std::string> appmgr_install_directory_id(const SfoFile &sfo, std::string_view key) {
    const SfoFile::SfoEntry *directory = nullptr;
    const SfoFile::SfoEntry *title = nullptr;
    for (const auto &entry : sfo.entries) {
        auto **field = entry.data.first == key ? &directory
            : entry.data.first == "TITLE_ID"   ? &title
                                               : nullptr;
        if (field) {
            if (*field)
                return std::nullopt;
            *field = &entry;
        }
    }
    const auto *selected = directory ? directory : title;
    if (!selected || selected->entry.data_fmt != SfoDataFormat::UTF8_NULL)
        return std::nullopt;
    const auto &value = selected->data.second;
    if (value.empty() || value == "." || value == ".."
        || value.find_first_of("/\\:") != std::string::npos || value.find('\0') != std::string::npos)
        return std::nullopt;
    return value;
}

std::optional<std::string> appmgr_savedata_id(const SfoFile &sfo) {
    return appmgr_install_directory_id(sfo, "INSTALL_DIR_SAVEDATA");
}

std::optional<std::string> appmgr_addcont_id(const SfoFile &sfo) {
    return appmgr_install_directory_id(sfo, "INSTALL_DIR_ADDCONT");
}

std::optional<AppMgrShellStringParam> appmgr_shell_string_param(int param) {
    switch (param) {
    case 6: return AppMgrShellStringParam{ "", 48 };
    case 7: return AppMgrShellStringParam{ "", 13 };
    case 8: return AppMgrShellStringParam{ "", 4 };
    case 9: return AppMgrShellStringParam{ "", 128 };
    case 10: return AppMgrShellStringParam{ "", 52 };
    case 12: return AppMgrShellStringParam{ "NPXS19999", 10 };
    case 14: return AppMgrShellStringParam{ "", 292 };
    default: return std::nullopt;
    }
}

std::optional<uint32_t> appmgr_sfo_attribute(const SfoFile &sfo, int param) {
    const std::string_view key = param == 15 ? "ATTRIBUTE" : param == 17 ? "ATTRIBUTE2"
                                                                         : "";
    if (key.empty())
        return std::nullopt;
    const auto entry = std::ranges::find_if(sfo.entries, [&](const auto &item) { return item.data.first == key; });
    if (entry == sfo.entries.end())
        return 0;
    if (entry->entry.data_fmt != SfoDataFormat::UINT32_T || entry->entry.data_len != 4 || entry->entry.data_max_len != 4)
        return std::nullopt;
    uint32_t value{};
    const auto &data = entry->data.second;
    const auto result = std::from_chars(data.data(), data.data() + data.size(), value);
    if (result.ec != std::errc{} || result.ptr != data.data() + data.size())
        return std::nullopt;
    return value;
}

std::optional<uint32_t> appmgr_sfo_version(SfoFile &sfo_file) {
    std::string version;
    if (!sfo::get_data_by_key(version, sfo_file, "APP_VER"))
        return 0;

    const auto is_digit = [](char value) { return value >= '0' && value <= '9'; };
    if (version.size() >= 4 && version[1] == '.' && is_digit(version[0]) && is_digit(version[2]) && is_digit(version[3]))
        return static_cast<uint32_t>(version[0] - '0') * 100 + static_cast<uint32_t>(version[2] - '0') * 10
            + static_cast<uint32_t>(version[3] - '0');
    if (version.size() >= 5 && version[2] == '.' && is_digit(version[0]) && is_digit(version[1]) && is_digit(version[3])
        && is_digit(version[4]))
        return static_cast<uint32_t>(version[0] - '0') * 1000 + static_cast<uint32_t>(version[1] - '0') * 100
            + static_cast<uint32_t>(version[3] - '0') * 10 + static_cast<uint32_t>(version[4] - '0');
    return 0;
}

std::optional<std::string> appmgr_sfo_category(const SfoFile &sfo_file) {
    const auto entry = std::ranges::find_if(sfo_file.entries, [](const auto &item) { return item.data.first == "CATEGORY"; });
    if (entry == sfo_file.entries.end() || entry->entry.data_fmt != SfoDataFormat::UTF8_NULL
        || entry->entry.data_len <= 2 || entry->entry.data_max_len != 4
        || entry->data.second.size() < 2 || entry->data.second.size() > 3)
        return std::nullopt;
    return entry->data.second;
}

static int write_app_param(MemState &mem, Address address, std::span<const uint8_t> bytes, const char *export_name) {
    const GuestMemoryRange range{ address, static_cast<uint32_t>(bytes.size()) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("{}: Invalid application parameter destination {}", export_name, log_hex(address));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    for (size_t i = 0; i < bytes.size(); ++i)
        *Ptr<uint8_t>(address + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return 0;
}

int appmgr_get_app_param_int(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param, Ptr<SceInt32> value,
    const char *export_name) {
    if (!value)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (param == 1) {
        const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!caller_pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const SceUID target_pid = pid ? pid : *caller_pid;
        SceInt32 application_type{};
        if (uses_shell_builtin_app_params(emuenv, thread_id, pid)) {
            application_type = 2;
        } else {
            SfoFile sfo_file{};
            const int result = get_process_sfo(emuenv, thread_id, target_pid, sfo_file);
            if (result < 0)
                return result;
            const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
            if (primary && primary->pid == target_pid && primary->is_shell()) {
                application_type = 2;
            } else {
                const auto category = appmgr_sfo_category(sfo_file);
                if (!category) {
                    LOG_ERROR("Invalid application category for process {}", target_pid);
                    return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
                }
                application_type = category->starts_with("gd") || category->starts_with("gp") ? 1 : 0;
            }
        }
        const auto thread = emuenv.kernel.get_thread(thread_id);
        if (!thread)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const std::array<uint8_t, 4> bytes{ static_cast<uint8_t>(application_type), static_cast<uint8_t>(application_type >> 8),
            static_cast<uint8_t>(application_type >> 16), static_cast<uint8_t>(application_type >> 24) };
        LOG_DEBUG("AppParamGetInt pid: {}, parameter: {}, application type: {}", target_pid, param, application_type);
        return write_app_param(thread->cpu->mem, value.address(), bytes, export_name);
    }
    if (param == 16) {
        const auto thread = emuenv.kernel.get_thread(thread_id);
        if (!thread)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const SceInt32 enter_button = emuenv.cfg.sys_button;
        const std::array<uint8_t, 4> bytes{ static_cast<uint8_t>(enter_button), static_cast<uint8_t>(enter_button >> 8),
            static_cast<uint8_t>(enter_button >> 16), static_cast<uint8_t>(enter_button >> 24) };
        LOG_DEBUG("AppParamGetInt pid: {}, parameter: {}, enter button: {}", pid, param, enter_button);
        return write_app_param(thread->cpu->mem, value.address(), bytes, export_name);
    }
    const bool is_attribute_param = param == 15 || param == 17;
    const bool is_savedata_metadata_param = param == 5 || param == 13;
    if (param != 3 && !is_attribute_param && !is_savedata_metadata_param) {
        LOG_ERROR("Application integer parameter {} is not implemented", param);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PARAM);
    }
    if (is_attribute_param && !is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_PERMISSION);
    if (uses_shell_builtin_app_params(emuenv, thread_id, pid)) {
        const auto thread = emuenv.kernel.get_thread(thread_id);
        if (!thread)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const std::array<uint8_t, 4> bytes{};
        LOG_DEBUG("AppParamGetInt pid: {}, parameter: {}, Shell value: 0", pid, param);
        return write_app_param(thread->cpu->mem, value.address(), bytes, export_name);
    }
    SfoFile sfo_file{};
    const int result = get_process_sfo(emuenv, thread_id, pid, sfo_file);
    if (result < 0)
        return result;
    const auto app_param = param == 3 ? appmgr_sfo_version(sfo_file)
        : is_savedata_metadata_param  ? std::optional<uint32_t>{ 0 }
                                      : appmgr_sfo_attribute(sfo_file, param);
    if (!app_param) {
        LOG_ERROR("Invalid application parameter {} for process {}", param, pid);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::array<uint8_t, 4> bytes{ static_cast<uint8_t>(*app_param), static_cast<uint8_t>(*app_param >> 8),
        static_cast<uint8_t>(*app_param >> 16), static_cast<uint8_t>(*app_param >> 24) };
    if (is_savedata_metadata_param)
        LOG_DEBUG("AppParamGetInt pid: {}, parameter: {}, savedata {} flags: {}", pid, param,
            param == 5 ? "ownership" : "environment", log_hex(*app_param));
    else
        LOG_DEBUG("AppParamGetInt pid: {}, parameter: {}, value: {}", pid, param, log_hex(*app_param));
    return write_app_param(thread->cpu->mem, value.address(), bytes, export_name);
}

int appmgr_get_app_param_string(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param,
    Ptr<char> output, SceSize length, const char *export_name) {
    if (!output)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (param == 100 || param == 101) {
        LOG_WARN("Application parameter cache is not implemented; using SFO parameter {}", param);
        param = param == 100 ? 6 : 9;
    }
    if (param < 6 || param > 14)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    if (uses_shell_builtin_app_params(emuenv, thread_id, pid)) {
        const auto shell_param = appmgr_shell_string_param(param);
        if (!shell_param)
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PARAM);
        if (length < shell_param->minimum_size)
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
        const auto thread = emuenv.kernel.get_thread(thread_id);
        if (!thread)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        length = std::min<SceSize>(length, 1024);
        std::vector<uint8_t> bytes(length, 0);
        std::copy(shell_param->value.begin(), shell_param->value.end(), bytes.begin());
        return write_app_param(thread->cpu->mem, output.address(), bytes, export_name);
    }
    SfoFile sfo_file{};
    const int result = get_process_sfo(emuenv, thread_id, pid, sfo_file);
    if (result < 0)
        return result;
    std::string value;
    if (param == 8) {
        if (length < 4)
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
        const auto category = appmgr_sfo_category(sfo_file);
        if (!category) {
            LOG_ERROR("Invalid application category for process {}", pid);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
        }
        value = *category;
    } else if (!sfo::get_data_by_id(value, sfo_file, param)) {
        LOG_ERROR("Application string parameter {} is unavailable for process {}", param, pid);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
    length = std::min<SceSize>(length, 1024);
    if (value.size() >= length)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    std::vector<uint8_t> bytes(length, 0);
    std::copy(value.begin(), value.end(), bytes.begin());
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return write_app_param(thread->cpu->mem, output.address(), bytes, export_name);
}

int appmgr_get_app_param_string_from_options(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int param,
    Ptr<char> output, Ptr<const sceAppMgrAppParamGetStringOptParam> options, const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = thread->cpu->mem;
    if (!options) {
        LOG_ERROR("Invalid application string parameter options {}", log_hex(options.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const GuestMemoryRange range{ options.address(), sizeof(sceAppMgrAppParamGetStringOptParam) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("Invalid application string parameter options {}", log_hex(options.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    SceSize length = 0;
    for (size_t i = 0; i < sizeof(length); ++i)
        length |= static_cast<SceSize>(*Ptr<const uint8_t>(options.address() + static_cast<Address>(i)).get(mem)) << (i * 8);
    unpin_guest_memory(mem, pin);
    return appmgr_get_app_param_string(emuenv, thread_id, pid, param, output, length, export_name);
}

int appmgr_receive_event(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrEvent> event, const char *export_name) {
    if (!event)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const GuestMemoryRange range{ event.address(), sizeof(SceAppMgrEvent) };
    const uint64_t pin = pin_guest_memory(thread->cpu->mem, std::span(&range, 1));
    if (!pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    auto *events = get_process_appmgr_events(emuenv, thread_id);
    if (!events) {
        unpin_guest_memory(thread->cpu->mem, pin);
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    }
    SceAppMgrEvent result{};
    if (!events->consume_launch_param()) {
        std::memcpy(event.get(thread->cpu->mem), &result, sizeof(result));
        unpin_guest_memory(thread->cpu->mem, pin);
        return RET_ERROR(SCE_APPMGR_ERROR_NO_EVENT);
    }
    result.event = 0x20000004;
    result.app_id = -1;
    std::memcpy(event.get(thread->cpu->mem), &result, sizeof(result));
    unpin_guest_memory(thread->cpu->mem, pin);
    return 0;
}

int appmgr_receive_event_num(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUInt32> event_num, const char *export_name) {
    if (!event_num)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const GuestMemoryRange range{ event_num.address(), sizeof(SceUInt32) };
    const uint64_t pin = pin_guest_memory(thread->cpu->mem, std::span(&range, 1));
    if (!pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto *events = get_process_appmgr_events(emuenv, thread_id);
    if (!events) {
        unpin_guest_memory(thread->cpu->mem, pin);
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    }
    *event_num.get(thread->cpu->mem) = events->pending_count();
    unpin_guest_memory(thread->cpu->mem, pin);
    return 0;
}

int resume_secondary_process_threads(SecondaryProcess &process) {
    std::vector<ThreadStatePtr> still_suspended;
    try {
        still_suspended.reserve(process.suspended_threads.size());
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Could not allocate resume state for app '{}'", process.title_id);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }

    int first_error = 0;
    for (auto it = process.suspended_threads.rbegin(); it != process.suspended_threads.rend(); ++it) {
        const int result = (*it)->vm_resume();
        if (result == SCE_KERNEL_ERROR_DORMANT)
            continue;
        if (result < 0) {
            LOG_ERROR("Could not resume thread {} for app '{}': {}", (*it)->id, process.title_id, log_hex(result));
            still_suspended.push_back(*it);
            if (first_error == 0)
                first_error = result;
        }
    }
    process.suspended_threads = std::move(still_suspended);
    if (first_error == 0)
        process.suspended = false;
    return first_error;
}

std::optional<SecondaryAppStatus> find_secondary_app_by_id(EmuEnvState &emuenv, SceUID app_id, bool include_initial_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->app_id && (process->app_id == app_id || (include_initial_id && process->state == SecondaryProcess::State::started && process->initial_app_id == app_id)))
            return make_secondary_app_status(*process);
    }
    return std::nullopt;
}

static std::optional<PendingShellLaunch> find_pending_shell_launch_by_id(EmuEnvState &emuenv, SceUID app_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->pending_shell_launches.begin(), processes->pending_shell_launches.end(),
        [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
    return it == processes->pending_shell_launches.end() ? std::nullopt : std::optional<PendingShellLaunch>(*it);
}

SceInt32 appmgr_start_background_app(EmuEnvState &emuenv, SceUID thread_id, SceUID app_id,
    bool event_slot_reserved, const char *export_name) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return SCE_KERNEL_ERROR_ERROR;
    std::unique_lock activation_lock(processes->activation_mutex);
    SecondaryProcess *process = nullptr;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &candidate) { return app_id != 0 && candidate->app_id == app_id; });
        if (it == processes->processes.end()) {
            if (event_slot_reserved)
                --processes->reserved_shell_events;
            return SCE_APPMGR_ERROR_APP_NOT_FOUND;
        }
        process = it->get();
        if (process->state == SecondaryProcess::State::started) {
            if (event_slot_reserved)
                --processes->reserved_shell_events;
            return 0;
        }
        if (process->state != SecondaryProcess::State::created) {
            if (event_slot_reserved)
                --processes->reserved_shell_events;
            return SCE_APPMGR_ERROR_BUSY;
        }
        if (!event_slot_reserved) {
            if (processes->shell_events.size() + processes->reserved_shell_events >= 180)
                return SCE_APPMGR_ERROR_BUSY;
            ++processes->reserved_shell_events;
        }
        process->state = SecondaryProcess::State::starting;
    }

    const SceInt32 result = appmgr_start_secondary_process(emuenv, *process);
    {
        const std::lock_guard lock(processes->mutex);
        --processes->reserved_shell_events;
        process->state = result < 0 ? (process->preloads_started ? SecondaryProcess::State::created : SecondaryProcess::State::start_failed)
                                    : SecondaryProcess::State::started;
        if (result >= 0) {
            SceAppMgrShellEvent event{};
            event.event = 18;
            appmgr_queue_shell_event(*processes, event);
        }
    }
    if (result < 0) {
        LOG_ERROR("Could not start background app {} (process {}): {}", log_hex(app_id), process->pid, log_hex(result));
        activation_lock.unlock();
        const int cleanup_result = appmgr_destroy_app_by_app_id(emuenv, thread_id, app_id, false, export_name, 2, false);
        if (cleanup_result < 0)
            LOG_ERROR("Could not clean up failed background app {}: {}", log_hex(app_id), log_hex(cleanup_result));
    }
    return result;
}

SceInt32 appmgr_activate_app(EmuEnvState &emuenv, SceInt32 app_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot activate an app without AppMgr process state");
        return SCE_KERNEL_ERROR_ERROR;
    }
    LOG_INFO("Shell requested activation of app {}", log_hex(app_id));
    const std::lock_guard activation_lock(processes->activation_mutex);
    SecondaryProcess *process = nullptr;
    constexpr size_t reserved_event_count = 1;
    {
        const std::lock_guard lock(processes->mutex);
        for (const auto &candidate : processes->processes) {
            if (candidate->app_id == app_id && app_id != 0) {
                process = candidate.get();
                break;
            }
        }
        if (!process)
            return SCE_APPMGR_ERROR_APP_NOT_FOUND;
        if (process->state == SecondaryProcess::State::starting)
            return SCE_APPMGR_ERROR_BUSY;
        if (process->state == SecondaryProcess::State::start_failed)
            return SCE_KERNEL_ERROR_ERROR;
        if (process->launch_status.process_attr & 1)
            return SCE_APPMGR_ERROR_INVALID;
        if (process->state == SecondaryProcess::State::started) {
            LOG_INFO("Resuming already-started app {} (process {}, previously_activated={})",
                log_hex(app_id), process->pid, process->activated);
            if (processes->shell_events.size() + processes->reserved_shell_events > 180 - reserved_event_count) {
                LOG_ERROR("Cannot activate app {}: Shell event queue is full", log_hex(app_id));
                return SCE_APPMGR_ERROR_BUSY;
            }
            ++processes->reserved_shell_events;
            auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
            const bool resumed_bgm = bgm && bgm->resume(process->pid);
            const int result = resume_secondary_process_threads(*process);
            if (result < 0) {
                if (resumed_bgm)
                    bgm->suspend(process->pid);
                --processes->reserved_shell_events;
                return result;
            }
            if (resumed_bgm)
                LOG_DEBUG("Restored BGM port for resumed app {}", log_hex(app_id));
            for (const auto &candidate : processes->processes)
                candidate->activated = candidate.get() == process;
            if (display::select_process_frame(emuenv.display, process->pid))
                emuenv.renderer->should_display = true;
            set_shared_fb_shell_render_port(emuenv, 1);
            SceAppMgrShellEvent event{};
            event.event = 15;
            event.data.app_request.app_id = app_id;
            appmgr_queue_shell_event(*processes, event);
            --processes->reserved_shell_events;
            return 0;
        }
        if (processes->shell_events.size() + processes->reserved_shell_events > 180 - reserved_event_count) {
            LOG_ERROR("Cannot activate app {}: Shell event queue is full", log_hex(app_id));
            return SCE_APPMGR_ERROR_BUSY;
        }
        processes->reserved_shell_events += reserved_event_count;
        process->state = SecondaryProcess::State::starting;
    }
    LOG_INFO("Starting newly launched app {} (process {}) for activation", log_hex(app_id), process->pid);
    const SceInt32 result = appmgr_start_secondary_process(emuenv, *process);
    {
        const std::lock_guard lock(processes->mutex);
        processes->reserved_shell_events -= reserved_event_count;
        process->state = result < 0 ? (process->preloads_started ? SecondaryProcess::State::created : SecondaryProcess::State::start_failed) : SecondaryProcess::State::started;
        if (result >= 0) {
            for (const auto &candidate : processes->processes)
                candidate->activated = candidate.get() == process;
            SceAppMgrShellEvent event{};
            event.event = 15;
            event.data.app_request.app_id = app_id;
            appmgr_queue_shell_event(*processes, event);
            if (display::select_process_frame(emuenv.display, process->pid))
                emuenv.renderer->should_display = true;
            set_shared_fb_shell_render_port(emuenv, 1);
        }
    }
    if (result < 0) {
        LOG_ERROR("Could not activate app {} (process {}): {}", log_hex(app_id), process->pid, log_hex(result));
        return result;
    }
    LOG_INFO("Shell activated app {} (process {}); activation event queued", log_hex(app_id), process->pid);
    return 0;
}

int appmgr_deactivate_app(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id, const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard activation_lock(processes->activation_mutex);
    SecondaryProcess *process = nullptr;
    constexpr size_t reserved_event_count = 1;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &candidate) { return app_id != 0 && candidate->app_id == app_id; });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        if ((*it)->state == SecondaryProcess::State::starting)
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        if (!(*it)->activated)
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
        if ((*it)->launch_status.process_attr & 1)
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
        if (processes->shell_events.size() + processes->reserved_shell_events > 180 - reserved_event_count) {
            LOG_ERROR("{}: Shell event queue is full while deactivating app {}", export_name, log_hex(app_id));
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }
        ++processes->reserved_shell_events;
        process = it->get();
    }
    const auto release_event_reservation = [&] {
        const std::lock_guard lock(processes->mutex);
        --processes->reserved_shell_events;
    };

    const auto shell_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    if (!shell_identity) {
        release_event_reservation();
        LOG_ERROR("Cannot deactivate app {}: Shell process identity is unavailable", log_hex(app_id));
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    bool was_displayed = false;
    bool primary_frame_available = false;
    {
        const std::lock_guard display_lock(emuenv.display.display_info_mutex);
        was_displayed = emuenv.display.active_display_pid == process->pid;
        primary_frame_available = static_cast<bool>(emuenv.display.sce_frame.base);
    }

    const bool keep_running = (process->launch_status.process_attr & 2) != 0;
    if (!keep_running) {
        const int result = suspend_secondary_process_threads(emuenv, *process);
        if (result < 0) {
            release_event_reservation();
            return RET_ERROR(result);
        }
        if (auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>(); bgm && bgm->suspend(process->pid))
            LOG_DEBUG("Released BGM port while suspending app {}", log_hex(app_id));
    }
    {
        const std::lock_guard lock(processes->mutex);
        process->activated = false;
        SceAppMgrShellEvent event{};
        event.event = 16;
        event.data.app_request.app_id = app_id;
        appmgr_queue_shell_event(*processes, event);
        --processes->reserved_shell_events;
    }
    LOG_INFO("Deactivated app {} (process {}, was_displayed={}, keep_running={}); Shell event 16 queued",
        log_hex(app_id), process->pid, was_displayed, keep_running);
    if (was_displayed) {
        const bool frame_changed = display::select_primary_display_frame(emuenv.display, shell_identity->pid);
        set_shared_fb_shell_render_port(emuenv, 1);
        if (frame_changed)
            emuenv.renderer->should_display = true;
        LOG_INFO("{}: Shell deactivated app {} (process {}) and restored its display frame (changed={}, frame_available={})",
            export_name, log_hex(app_id), process->pid, frame_changed, primary_frame_available);
    }
    return 0;
}

static bool write_appmgr_shell_event(MemState &mem, Ptr<SceAppMgrShellEvent> destination, const SceAppMgrShellEvent &event) {
    const GuestMemoryRange range{ destination.address(), sizeof(event) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return false;
    const auto *bytes = reinterpret_cast<const uint8_t *>(&event);
    for (size_t i = 0; i < sizeof(event); ++i)
        *Ptr<uint8_t>(destination.address() + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return true;
}

static bool has_load_exec_shell_events(const std::deque<SceAppMgrShellEvent> &events, SceInt32 app_id) {
    int state = 0;
    for (auto event = events.rbegin(); event != events.rend(); ++event) {
        if (event->event == 3 && event->data.lifecycle.app_id == app_id
            && event->data.lifecycle.relaunch_pending == 1 && state == 0) {
            state = 1;
        } else if (event->event == 2 && event->data.loaded.app_id == app_id && state == 1) {
            state = 2;
        } else if (event->event == 4 && event->data.lifecycle.app_id == app_id
            && event->data.lifecycle.relaunch_pending == 1 && state == 2) {
            state = 3;
        }
    }
    return state == 3;
}

static bool remove_load_exec_shell_events(std::deque<SceAppMgrShellEvent> &events, SceInt32 app_id) {
    const size_t missing = events.size();
    size_t unloading_index = missing;
    size_t loaded_index = missing;
    for (size_t index = events.size(); index > 0; --index) {
        const auto &event = events[index - 1];
        if (unloading_index == missing && event.event == 3 && event.data.lifecycle.app_id == app_id
            && event.data.lifecycle.relaunch_pending == 1)
            unloading_index = index - 1;
        if (loaded_index == missing && event.event == 2 && event.data.loaded.app_id == app_id)
            loaded_index = index - 1;
    }
    if (unloading_index == missing || loaded_index == missing)
        return false;
    const size_t later_index = std::max(unloading_index, loaded_index);
    const size_t earlier_index = std::min(unloading_index, loaded_index);
    events.erase(events.begin() + later_index);
    events.erase(events.begin() + earlier_index);
    return true;
}

void appmgr_queue_shell_event(AppMgrProcesses &processes, const SceAppMgrShellEvent &event) {
    const SceInt32 event_type = event.event;
    if ((event_type & ~4) == 8 || event_type == 13 || event_type == 17 || event_type == 18 || event_type == 19) {
        for (auto &queued_event : processes.shell_events) {
            if (queued_event.event != event_type)
                continue;
            if ((event_type & ~4) == 8) {
                queued_event = event;
                return;
            }
            if (event_type == 13) {
                if (queued_event.data.livearea_mode.process_id != event.data.livearea_mode.process_id
                    || queued_event.data.livearea_mode.app_id != event.data.livearea_mode.app_id)
                    continue;
                queued_event.data.livearea_mode.mode = event.data.livearea_mode.mode;
            }
            return;
        }
    }
    if (event_type == 4 && event.data.lifecycle.relaunch_pending == 1
        && has_load_exec_shell_events(processes.shell_events, event.data.lifecycle.app_id)) {
        if (remove_load_exec_shell_events(processes.shell_events, event.data.lifecycle.app_id))
            return;
        LOG_ERROR("Could not remove duplicate Shell LoadExec events for app {}", log_hex(event.data.lifecycle.app_id));
    }
    processes.shell_events.push_back(event);
    if (event_type == 2) {
        LOG_INFO("Queued Shell event 2 for app {} (process {}, queue size {})",
            log_hex(event.data.loaded.app_id), log_hex(event.data.loaded.process_id), processes.shell_events.size());
    } else if (event_type == 15 || event_type == 16) {
        LOG_INFO("Queued Shell event {} for app {} (queue size {})",
            event_type, log_hex(event.data.app_request.app_id), processes.shell_events.size());
    }
}

int appmgr_receive_shell_event(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrShellEvent> event,
    const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    if (!event)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    std::optional<SceUID> pending_destroy_app_id;
    std::optional<SecondaryProcessLoadExec> pending_load_exec;
    {
        const std::lock_guard lock(processes->mutex);
        if (!processes->pending_destroy_app_ids.empty()) {
            pending_destroy_app_id = processes->pending_destroy_app_ids.front();
            processes->pending_destroy_app_ids.pop_front();
            const auto process = std::find_if(processes->processes.begin(), processes->processes.end(),
                [&pending_destroy_app_id](const auto &candidate) {
                    return candidate->app_id == *pending_destroy_app_id;
                });
            if (process != processes->processes.end() && (*process)->pending_load_exec) {
                pending_load_exec = std::move((*process)->pending_load_exec);
                (*process)->pending_load_exec.reset();
            }
        }
    }
    if (pending_destroy_app_id) {
        const int destroy_result = appmgr_destroy_app_by_app_id(emuenv, thread_id, *pending_destroy_app_id,
            false, "sceAppMgrDestroyAppByName", pending_load_exec ? 5 : 0, pending_load_exec.has_value());
        if (destroy_result < 0) {
            LOG_ERROR("Deferred destruction of app {} failed: {}", log_hex(*pending_destroy_app_id), log_hex(destroy_result));
            return destroy_result;
        }
        if (pending_load_exec) {
            const int relaunch_result = appmgr_relaunch_secondary_process(emuenv, thread_id,
                std::move(*pending_load_exec), export_name);
            if (relaunch_result < 0) {
                LOG_ERROR("Deferred LoadExec relaunch for app {} failed: {}", log_hex(*pending_destroy_app_id), log_hex(relaunch_result));
                return relaunch_result;
            }
        }
    }
    int result = RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
    bool delivered_shell_launch_event = false;
    SceUID delivered_shell_app_id = 0;
    SceUInt32 delivered_event_type = 0;
    SceUID delivered_process_id = 0;
    SceUID delivered_app_id = 0;
    {
        const std::lock_guard lock(processes->mutex);
        if (!processes->shell_events.empty()) {
            const auto &queued_event = processes->shell_events.front();
            if (write_appmgr_shell_event(thread->cpu->mem, event, queued_event)) {
                delivered_event_type = queued_event.event;
                if (queued_event.event == 2) {
                    delivered_process_id = queued_event.data.loaded.process_id;
                    delivered_app_id = queued_event.data.loaded.app_id;
                } else if (queued_event.event == 15 || queued_event.event == 16) {
                    delivered_app_id = queued_event.data.app_request.app_id;
                }
                if (queued_event.event == 6) {
                    delivered_shell_launch_event = true;
                    delivered_shell_app_id = queued_event.data.launch_by_name.app_ids[0];
                }
                processes->shell_events.pop_front();
                result = 0;
            } else {
                LOG_ERROR("{}: Invalid Shell event destination {}", export_name, log_hex(event.address()));
                result = RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
        }
    }
    if (delivered_shell_launch_event)
        LOG_INFO("{} delivered Shell launch event 6 to thread {} for app {}", export_name, thread_id,
            log_hex(delivered_shell_app_id));
    if (delivered_event_type == 2 || delivered_event_type == 15 || delivered_event_type == 16)
        LOG_INFO("{} delivered Shell event {} to thread {} for app {} (process {})",
            export_name, delivered_event_type, thread_id, log_hex(delivered_app_id), log_hex(delivered_process_id));
    return result;
}

int appmgr_destroy_secondary_process(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool pending_only, const char *export_name, SceInt32 exit_reason, bool relaunch_pending,
    bool system_program_authorized) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!system_program_authorized && !is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    const std::lock_guard activation_lock(processes->activation_mutex);
    SecondaryProcess *process = nullptr;
    SceUID process_id = 0;
    {
        const std::lock_guard lock(processes->mutex);
        if (pending_only) {
            const auto pending = std::find_if(processes->pending_shell_launches.begin(), processes->pending_shell_launches.end(),
                [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
            if (pending != processes->pending_shell_launches.end()) {
                std::erase_if(processes->shell_events, [app_id](const auto &event) {
                    return event.event == 6 && event.data.launch_by_name.app_ids[0] == app_id;
                });
                processes->pending_shell_launches.erase(pending);
                LOG_DEBUG("{} cancelled pending Shell launch {}", export_name, log_hex(app_id));
                return 0;
            }
        }
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &candidate) { return app_id != 0 && candidate->app_id == app_id; });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        if (&(*it)->mem == &thread->cpu->mem) {
            LOG_ERROR("{}: synchronous destruction of the calling process is not allowed", export_name);
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }
        if ((*it)->state == SecondaryProcess::State::starting)
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        if (pending_only && (*it)->state != SecondaryProcess::State::created)
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
        if (!pending_only && processes->shell_events.size() + processes->reserved_shell_events > 178) {
            LOG_ERROR("{}: Shell event queue is full while destroying app {}", export_name, log_hex(app_id));
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }
        process = it->get();
        process_id = process->pid;
        if (process->title_id == "NPXS10083") {
            LOG_DEBUG("WebView lifecycle {}: caller process={} thread={} ('{}') destroying app={} process={} pending_only={} exit_reason={} relaunch_pending={}",
                export_name, caller_process_id.value_or(0), thread_id, thread->name, log_hex(app_id), process_id, pending_only, log_hex(exit_reason), relaunch_pending);
        }
        if (!pending_only) {
            processes->reserved_shell_events += 2;
            SceAppMgrShellEvent unloading_event{};
            unloading_event.event = 3;
            unloading_event.data.lifecycle.process_id = process_id;
            unloading_event.data.lifecycle.exit_reason = exit_reason;
            unloading_event.data.lifecycle.source_pid = process->launch_status.launch_source_process_id;
            unloading_event.data.lifecycle.self_quit = 0;
            unloading_event.data.lifecycle.app_id = app_id;
            unloading_event.data.lifecycle.source_app_id = process->launch_status.launch_source_app_id;
            unloading_event.data.lifecycle.relaunch_pending = relaunch_pending;
            std::copy_n(process->title_id.begin(),
                std::min(process->title_id.size(), sizeof(unloading_event.data.lifecycle.app_name)),
                unloading_event.data.lifecycle.app_name);
            appmgr_queue_shell_event(*processes, unloading_event);
            --processes->reserved_shell_events;
        }
        process->state = SecondaryProcess::State::starting;
    }

    const auto release_event_reservation = [&] {
        if (!pending_only) {
            const std::lock_guard lock(processes->mutex);
            --processes->reserved_shell_events;
        }
    };
    const auto fail_stopped_process = [&](SceInt32 error) {
        release_event_reservation();
        return RET_ERROR(error);
    };
    SceUID shell_pid = 0;
    if (const auto identity = emuenv.kernel.get_process_identity(emuenv.mem))
        shell_pid = identity->pid;
    bool was_displayed = false;
    {
        const std::lock_guard display_lock(emuenv.display.display_info_mutex);
        was_displayed = emuenv.display.active_display_pid == process_id;
    }
    const bool frame_changed = was_displayed && display::select_primary_display_frame(emuenv.display, shell_pid);
    if (was_displayed)
        set_shared_fb_shell_render_port(emuenv, 1);

    if (auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>())
        bgm->release(process_id);
    process->netctl.deinit();
    process->net.deinit();
    {
        ThreadHostWait host_wait(thread);
        emuenv.kernel.stop_threads_in_address_space(process->mem);
    }
    if (!pending_only && emuenv.app.secondary_process_destroyed_callback)
        emuenv.app.secondary_process_destroyed_callback(process_id);
    emuenv.net.driver_activity.remove_process(process_id);
    process->suspended_threads.clear();
    const bool frame_cleared = display::clear_process_frame(emuenv.display, process_id);
    if (frame_changed || frame_cleared)
        emuenv.renderer->should_display = true;
    {
        const std::lock_guard lock(processes->mutex);
        process->activated = false;
        process->state = SecondaryProcess::State::start_failed;
    }
    bool has_gxm_state = false;
    {
        const std::lock_guard lock(emuenv.gxm.process_states_mutex);
        has_gxm_state = emuenv.gxm.process_states.contains(&process->mem);
    }
    if (has_gxm_state) {
        const SceInt32 gxm_result = gxm::terminate_secondary_process_gxm(emuenv, process->mem, thread_id);
        if (gxm_result < 0) {
            LOG_ERROR("{}: Could not terminate GXM state while destroying app {}: {}", export_name, log_hex(app_id), log_hex(gxm_result));
            return fail_stopped_process(gxm_result);
        }
    }
    appmgr_release_process_state(emuenv, process->mem);
    if (!emuenv.kernel.release_thread_address_space(process->mem)) {
        LOG_ERROR("{}: Could not release the address space while destroying app {}", export_name, log_hex(app_id));
        return fail_stopped_process(SCE_KERNEL_ERROR_ERROR);
    }

    {
        const std::lock_guard lock(processes->mutex);
        if (!pending_only) {
            SceAppMgrShellEvent unloaded_event{};
            unloaded_event.event = 4;
            unloaded_event.data.lifecycle.process_id = process_id;
            unloaded_event.data.lifecycle.exit_reason = exit_reason;
            unloaded_event.data.lifecycle.source_pid = process->launch_status.launch_source_process_id;
            unloaded_event.data.lifecycle.self_quit = 0;
            unloaded_event.data.lifecycle.app_id = app_id;
            unloaded_event.data.lifecycle.source_app_id = process->launch_status.launch_source_app_id;
            unloaded_event.data.lifecycle.relaunch_pending = relaunch_pending;
            std::copy_n(process->title_id.begin(),
                std::min(process->title_id.size(), sizeof(unloaded_event.data.lifecycle.app_name)),
                unloaded_event.data.lifecycle.app_name);
            processes->unloaded_apps.push_back(make_secondary_app_status(*process));
            if (processes->unloaded_apps.size() > MAX_UNLOADED_APP_STATUS_COUNT)
                processes->unloaded_apps.pop_front();
            appmgr_queue_shell_event(*processes, unloaded_event);
            --processes->reserved_shell_events;
        }

        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [process](const auto &candidate) { return candidate.get() == process; });
        if (it == processes->processes.end()) {
            LOG_ERROR("{}: Destroyed app {} disappeared from AppMgr process state", export_name, log_hex(app_id));
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        processes->processes.erase(it);
    }
    const auto unmount_source_for_process = [process_id, export_name](IOState &io) {
        if (io.device_paths.trophy_source_process_id != process_id)
            return;
        if (!vfs::unmount_trophy_data(io, "trophy_src0:")) {
            LOG_ERROR("{}: Could not unmount Trophy source mount for destroyed process {}", export_name, process_id);
            return;
        }
        LOG_INFO("{}: Unmounted Trophy source mount for destroyed process {}", export_name, process_id);
    };
    unmount_source_for_process(emuenv.io);
    std::vector<IOState *> process_io_states;
    {
        const std::lock_guard lock(processes->mutex);
        process_io_states.reserve(processes->processes.size());
        for (const auto &candidate : processes->processes)
            process_io_states.push_back(&candidate->io);
    }
    for (IOState *process_io : process_io_states)
        unmount_source_for_process(*process_io);
    if (pending_only)
        LOG_DEBUG("Cancelled pending app {} (process {})", log_hex(app_id), process_id);
    else
        LOG_DEBUG("Destroyed app {} (process {}) and queued its Shell unload event", log_hex(app_id), process_id);
    return 0;
}

static std::optional<SceUID> find_budget_process_to_destroy(EmuEnvState &emuenv, SceUID excluded_app_id,
    AppMgrBudgetType budget_type) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto process = std::ranges::find_if(processes->processes, [excluded_app_id, budget_type](const auto &candidate) {
        return candidate->app_id != excluded_app_id
            && (candidate->state == SecondaryProcess::State::starting || candidate->state == SecondaryProcess::State::started)
            && candidate->launch_status.budget_type == static_cast<SceUInt8>(budget_type);
    });
    return process == processes->processes.end() ? std::nullopt : std::optional<SceUID>((*process)->app_id);
}

static int destroy_budget_processes(EmuEnvState &emuenv, SceUID thread_id, SceUID excluded_app_id,
    AppMgrBudgetType budget_type, bool destroy_all, const char *export_name) {
    do {
        const auto app_id = find_budget_process_to_destroy(emuenv, excluded_app_id, budget_type);
        if (!app_id)
            return 0;
        const int result = appmgr_destroy_app_by_app_id(emuenv, thread_id, *app_id, false, export_name, 3, false);
        if (result == static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND))
            continue;
        if (result < 0)
            return result;
        if (!destroy_all)
            return 0;
    } while (true);
}

AppMgrBudgetType appmgr_budget_type_for_launch(SceUInt32 budget_size) {
    return budget_size == 0 ? AppMgrBudgetType::game : AppMgrBudgetType::mini;
}

struct AppMgrLaunchRequest {
    std::string app_path;
    std::optional<SceUInt32> budget_size;
    std::optional<AppMgrBudgetType> budget_type;
    SceUInt32 process_attr = 0;
    SceUInt32 physical_contiguous_size = 0;
    AppMgrInfobarState infobar{};
    SceUInt32 launch_argument_marker = 1;
    std::array<char, 32> proxy_app_name{};
    SceUInt32 launch_origin = 0;
    bool use_common_dialog = false;
    SceUInt32 enlarge_game_memory_size = 0;
};

static AppMgrLaunchRequest make_appmgr_launch_request(std::string app_path,
    std::optional<SceUInt32> budget_size, SceUInt32 process_attr, const AppMgrLaunchOption *option) {
    AppMgrLaunchRequest request{};
    request.app_path = std::move(app_path);
    request.budget_size = budget_size;
    request.process_attr = process_attr;
    if (budget_size)
        request.budget_type = appmgr_budget_type_for_launch(*budget_size);
    if (!option)
        return request;

    request.physical_contiguous_size = option->physical_contiguous_size;
    request.infobar = option->infobar;
    request.launch_argument_marker = option->launch_argument_marker;
    std::copy_n(option->proxy_app_name, request.proxy_app_name.size(), request.proxy_app_name.begin());
    request.proxy_app_name.back() = '\0';
    request.launch_origin = option->launch_origin == 1 ? 1 : 0;
    request.use_common_dialog = option->use_common_dialog != 0;
    request.enlarge_game_memory_size = option->enlarge_game_memory_size;
    return request;
}

static ProcessBudgetType process_budget_type_for_launch(AppMgrBudgetType budget_type) {
    switch (budget_type) {
    case AppMgrBudgetType::mini:
        return ProcessBudgetType::mini;
    case AppMgrBudgetType::game:
        return ProcessBudgetType::game;
    case AppMgrBudgetType::system:
        return ProcessBudgetType::system;
    }
    return ProcessBudgetType::game;
}

int appmgr_arbitrate_launch_budget(EmuEnvState &emuenv, SceUID thread_id, SceUID excluded_app_id,
    AppMgrBudgetType budget_type, SceUInt32 process_attr, SceUInt32 enlarge_game_memory_size,
    const char *export_name) {
    if (budget_type != AppMgrBudgetType::game)
        return 0;
    if (enlarge_game_memory_size != 0) {
        const int result = destroy_budget_processes(emuenv, thread_id, excluded_app_id,
            AppMgrBudgetType::mini, true, export_name);
        if (result < 0)
            return result;
    }
    const auto game_app = find_budget_process_to_destroy(emuenv, excluded_app_id, AppMgrBudgetType::game);
    if (!game_app)
        return 0;
    if (process_attr & 4)
        return static_cast<int>(SCE_APPMGR_ERROR_GAME_BUDGET);
    return destroy_budget_processes(emuenv, thread_id, excluded_app_id,
        AppMgrBudgetType::game, true, export_name);
}

int appmgr_destroy_other_apps(EmuEnvState &emuenv, SceUID thread_id, SceInt32 preserved_app_id,
    const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    std::vector<SceInt32> app_ids;
    {
        const std::lock_guard lock(processes->mutex);
        const bool preserve_exists = std::ranges::any_of(processes->processes, [preserved_app_id](const auto &process) {
            return preserved_app_id != 0 && process->app_id == preserved_app_id;
        });
        if (!preserve_exists) {
            LOG_ERROR("{}: app {} to preserve was not found", export_name, log_hex(preserved_app_id));
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        }
        try {
            app_ids.reserve(processes->processes.size());
            for (const auto &process : processes->processes) {
                const bool runs_in_background = (process->launch_status.process_attr & 1)
                    || (process->self_eboot_param && (process->self_eboot_param->attribute & 1));
                if (process->app_id && process->app_id != preserved_app_id
                    && process->launch_status.budget_type != static_cast<SceUInt8>(AppMgrBudgetType::system)
                    && !runs_in_background)
                    app_ids.push_back(process->app_id);
            }
        } catch (const std::bad_alloc &) {
            LOG_ERROR("{}: could not allocate app list", export_name);
            return static_cast<int>(SCE_KERNEL_ERROR_NO_MEMORY);
        }
    }

    for (const SceInt32 app_id : app_ids) {
        const int result = appmgr_destroy_app_by_app_id(emuenv, thread_id, app_id, false, export_name, 0, false);
        if (result < 0) {
            LOG_ERROR("{}: could not destroy other app {}: {}", export_name, log_hex(app_id), log_hex(result));
            return result;
        }
    }
    LOG_INFO("{}: destroyed {} other app(s), preserving app {}", export_name, app_ids.size(), log_hex(preserved_app_id));
    return 0;
}

int appmgr_queue_secondary_process_exit(EmuEnvState &emuenv, SceUID thread_id, bool nonblocking) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot queue secondary process exit without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }

    const auto &mem = thread->cpu->mem;
    std::unique_lock activation_lock(processes->activation_mutex, std::defer_lock);
    if (nonblocking) {
        if (!activation_lock.try_lock())
            return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
    } else {
        activation_lock.lock();
    }
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [&mem](const auto &process) { return &process->mem == &mem; });
    if (it == processes->processes.end() || !(*it)->app_id) {
        LOG_ERROR("Cannot find AppMgr state for exiting secondary thread {}", thread_id);
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }

    const SceUID app_id = (*it)->app_id;
    if (std::ranges::find(processes->pending_destroy_app_ids, app_id) != processes->pending_destroy_app_ids.end())
        return 0;
    if (processes->shell_events.size() + processes->reserved_shell_events >= 179)
        return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
    try {
        processes->pending_destroy_app_ids.push_back(app_id);
        try {
            SceAppMgrShellEvent event{};
            event.event = 18;
            appmgr_queue_shell_event(*processes, event);
        } catch (const std::bad_alloc &) {
            processes->pending_destroy_app_ids.pop_back();
            throw;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Could not queue exit cleanup for secondary app {}", log_hex(app_id));
        return static_cast<int>(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    LOG_DEBUG("Queued cleanup for exiting secondary app {} (process {})", log_hex(app_id), (*it)->pid);
    return 0;
}

int appmgr_queue_secondary_process_load_exec(EmuEnvState &emuenv, SceUID thread_id,
    std::string relative_self_path, std::vector<std::string> arguments, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: cannot queue secondary LoadExec without AppMgr process state", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    const auto &mem = thread->cpu->mem;
    const std::lock_guard activation_lock(processes->activation_mutex);
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [&mem](const auto &process) { return &process->mem == &mem; });
    if (it == processes->processes.end() || !(*it)->app_id) {
        LOG_ERROR("{}: cannot find AppMgr state for LoadExec from secondary thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    SecondaryProcess &process = **it;
    const SceUID app_id = process.app_id;
    if (process.pending_load_exec
        || std::ranges::find(processes->pending_destroy_app_ids, app_id) != processes->pending_destroy_app_ids.end())
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    if (process.state != SecondaryProcess::State::started)
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    if (process.launch_status.budget_type != static_cast<SceUInt8>(AppMgrBudgetType::game))
        return RET_ERROR(SCE_APPMGR_ERROR_SHELL_ONLY);
    if (processes->shell_events.size() + processes->reserved_shell_events > 175)
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);

    SecondaryProcessLoadExec request{};
    try {
        request.app_id = process.app_id;
        request.initial_app_id = process.initial_app_id;
        request.activated = process.activated;
        request.app_path = process.io.app_path;
        request.relative_self_path = std::move(relative_self_path);
        request.title_id = process.title_id;
        request.user_id = process.io.user_id;
        request.user_name = process.io.user_name;
        request.launch_param = process.launch_param;
        request.arguments = std::move(arguments);
        request.launch_status = process.launch_status;
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not capture LoadExec state for secondary app {}", export_name, log_hex(app_id));
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    request.redirect_stdio = process.io.redirect_stdio;
    request.process_attr = process.launch_status.process_attr;
    request.launch_mode = process.launch_status.launch_mode;
    request.ux0_app = process.io.app_path.starts_with("ux0:app/")
        && std::string_view(process.io.app_path).substr(8) == process.title_id;
    request.pd0_app = process.io.app_path.starts_with("pd0:app/")
        && std::string_view(process.io.app_path).substr(8) == process.title_id;
    request.firmware_app = request.pd0_app || process.io.app_path.starts_with("vs0:");
    if (!request.ux0_app && !request.pd0_app && !request.firmware_app) {
        LOG_ERROR("{}: cannot LoadExec from unsupported app path '{}'", export_name, process.io.app_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
    }

    try {
        processes->pending_destroy_app_ids.push_back(app_id);
        try {
            process.pending_load_exec.emplace(std::move(request));
            SceAppMgrShellEvent event{};
            event.event = 18;
            appmgr_queue_shell_event(*processes, event);
        } catch (const std::bad_alloc &) {
            processes->pending_destroy_app_ids.pop_back();
            process.pending_load_exec.reset();
            throw;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: could not queue LoadExec cleanup for secondary app {}", export_name, log_hex(app_id));
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    LOG_DEBUG("Queued LoadExec replacement for secondary app {} (process {})", log_hex(app_id), process.pid);
    return 0;
}

struct AppMgrLoadExecPath {
    std::string supplied_path;
    std::string exec_path;
};

static SceInt32 parse_appmgr_load_exec_path(const MemState &mem, Ptr<const char> app_path,
    AppMgrLoadExecPath &result, const char *export_name) {
    if (!app_path)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    std::string path;
    if (!read_mount_string(mem, app_path, 255, path) || path.empty())
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
    if (!path.starts_with("app0:"))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
    size_t relative_path_offset = 5;
    if (relative_path_offset < path.size()
        && (path[relative_path_offset] == '/' || path[relative_path_offset] == '\\'))
        ++relative_path_offset;
    std::string exec_path = path.substr(relative_path_offset);
    if (exec_path.empty() || exec_path == "." || exec_path == ".."
        || exec_path.find_first_of("/\\:") != std::string::npos)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
    result = { std::move(path), std::move(exec_path) };
    return 0;
}

static SceInt32 parse_appmgr_load_exec_arguments(const MemState &mem, Ptr<char> const argv[],
    std::vector<std::string> &arguments, const char *export_name) {
    arguments.clear();
    size_t argument_size = 0;
    bool argv_terminated = !argv;
    if (!argv)
        return 0;
    for (size_t i = 0; i <= 1024; ++i) {
        const Ptr<char> argument = argv[i];
        if (!argument) {
            argv_terminated = true;
            break;
        }
        const size_t available = 1024 - argument_size;
        if (available == 0)
            return RET_ERROR(SCE_APPMGR_ERROR_TOO_LONG_ARGV);
        std::string value;
        const size_t max_argument_length = available - 1;
        if (!read_mount_string(mem, Ptr<const char>(argument.address()), max_argument_length, value)) {
            if (argument.address() <= std::numeric_limits<Address>::max() - max_argument_length
                && Ptr<const char>(argument.address() + static_cast<Address>(max_argument_length)).valid(mem))
                return RET_ERROR(SCE_APPMGR_ERROR_TOO_LONG_ARGV);
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        argument_size += value.size() + 1;
        LOG_INFO("sceAppMgrLoadExec run with argument at {}: {}", i, value);
        arguments.emplace_back(std::move(value));
    }
    if (!argv_terminated)
        return RET_ERROR(SCE_APPMGR_ERROR_TOO_LONG_ARGV);
    return 0;
}

SceInt32 appmgr_load_exec(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_path,
    Ptr<char> const argv[], const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const bool primary_process = emuenv.kernel.is_primary_address_space(thread->cpu->mem);
    if (primary_process) {
        if (const SceInt32 error = emuenv.kernel.check_primary_address_space_access(thread_id, "LoadExec"))
            return RET_ERROR(error);
        const auto identity = emuenv.kernel.get_process_identity(thread->cpu->mem);
        if (!identity || identity->is_shell()
            || (identity->self_eboot_param && identity->self_eboot_param->app_mem_size_kb != 0))
            return RET_ERROR(SCE_APPMGR_ERROR_SHELL_ONLY);
    }
    AppMgrLoadExecPath load_exec_path;
    if (const SceInt32 error = parse_appmgr_load_exec_path(thread->cpu->mem, app_path, load_exec_path, export_name))
        return error;
    LOG_INFO("sceAppMgrLoadExec run self: {}", load_exec_path.supplied_path);
    vfs::FileBuffer exec_buffer;
    const auto mounted_exec_path = "app0:/" + load_exec_path.exec_path;
    IOState *process_io = find_process_io(emuenv, thread->cpu->mem);
    if (!process_io) {
        LOG_ERROR("{}: cannot find IO state for process {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const bool has_application_game_data = process_io->virtual_pfs_mounts.contains(vfs::application_game_data_base_key);
    const bool read_exec = primary_process && !has_application_game_data
        ? vfs::read_app_file(exec_buffer, emuenv.vita_fs_path, process_io->app_path, load_exec_path.exec_path, process_io->title_id)
        : read_file_to_buffer(*process_io, mounted_exec_path.c_str(), emuenv.vita_fs_path, exec_buffer, export_name);
    if (!read_exec)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);

    std::vector<std::string> exec_argv;
    if (const SceInt32 error = parse_appmgr_load_exec_arguments(thread->cpu->mem, argv, exec_argv, export_name))
        return error;

    if (primary_process) {
        if (const SceInt32 error = emuenv.kernel.request_process_exit(thread_id, 0,
                AppLaunchRequest{ .app_path = process_io->app_path, .self_path = load_exec_path.exec_path, .argv = std::move(exec_argv), .reason = AppLaunchReason::LoadExec }))
            return RET_ERROR(error);
    } else {
        const int queue_result = appmgr_queue_secondary_process_load_exec(emuenv, thread_id,
            load_exec_path.exec_path, std::move(exec_argv), export_name);
        if (queue_result < 0)
            return queue_result;
        thread->exit(0);
    }
    return SCE_KERNEL_OK;
}

IOState *begin_secondary_sysmodule_load(EmuEnvState &emuenv, const MemState &mem, SceUInt32 module_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot load a secondary system module without AppMgr process state");
        return nullptr;
    }
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem != &mem)
            continue;
        if (!process->sysmodules_loading.insert(module_id).second) {
            LOG_ERROR("System module {} is already being loaded in process {}", log_hex(module_id), process->pid);
            return nullptr;
        }
        return &process->io;
    }
    LOG_ERROR("Cannot find the AppMgr process for system module {}", log_hex(module_id));
    return nullptr;
}

void end_secondary_sysmodule_load(EmuEnvState &emuenv, const MemState &mem, SceUInt32 module_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot release a secondary system module reservation without AppMgr process state");
        return;
    }
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem == &mem) {
            if (process->sysmodules_loading.erase(module_id) != 1)
                LOG_ERROR("System module {} had no load reservation in process {}", log_hex(module_id), process->pid);
            return;
        }
    }
    LOG_ERROR("Cannot release system module {}: secondary process not found", log_hex(module_id));
}

SceUID open_secondary_process_terminal(EmuEnvState &emuenv, const MemState &mem, const char *path, int flags, const char *export_name) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot open secondary process terminal without AppMgr process state");
        return SCE_KERNEL_ERROR_ERROR;
    }
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem == &mem)
            return open_file(process->io, path, flags, 0, emuenv.vita_fs_path, export_name);
    }
    LOG_ERROR("Cannot open terminal: secondary process not found");
    return SCE_KERNEL_ERROR_ERROR;
}

std::optional<SecondaryAppStatus> find_unloaded_app_by_id(EmuEnvState &emuenv, SceUID app_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->unloaded_apps.rbegin(), processes->unloaded_apps.rend(),
        [app_id](const auto &app) { return app.status.app_id == app_id; });
    return it == processes->unloaded_apps.rend() ? std::nullopt : std::optional<SecondaryAppStatus>(*it);
}

std::optional<SecondaryAppStatus> find_secondary_app_by_pid(EmuEnvState &emuenv, SceUID pid) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->app_id && process->pid == pid)
            return make_secondary_app_status(*process);
    }
    return std::nullopt;
}

std::optional<ProcessTitleInfo> find_process_title_info_by_pid(EmuEnvState &emuenv, SceUID pid) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->app_id && process->pid == pid)
            return ProcessTitleInfo{ process->title_id, process->title_name };
    }
    return std::nullopt;
}

std::optional<SecondaryAppStatus> find_active_secondary_app(EmuEnvState &emuenv) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto active = std::ranges::find_if(processes->processes, [](const auto &process) {
        return process->activated && process->state == SecondaryProcess::State::started;
    });
    return active == processes->processes.end() ? std::nullopt : std::optional<SecondaryAppStatus>(make_secondary_app_status(**active));
}

std::optional<SecondaryAppStatus> find_game_budget_secondary_app(EmuEnvState &emuenv) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto app = std::ranges::find_if(processes->processes, [](const auto &process) {
        return process->pid >= 0 && process->app_id && process->state != SecondaryProcess::State::start_failed
            && process->launch_status.budget_type == static_cast<SceUInt8>(AppMgrBudgetType::game);
    });
    return app == processes->processes.end() ? std::nullopt : std::optional<SecondaryAppStatus>(make_secondary_app_status(**app));
}

std::optional<SecondaryAppStatus> find_secondary_app_by_name(EmuEnvState &emuenv, std::string_view name) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->app_id && process->title_id == name)
            return make_secondary_app_status(*process);
    }
    return std::nullopt;
}

int appmgr_capture_framebuf_iftu_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    Ptr<const void> frame_buf, const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_SHELL_ONLY);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!frame_buf)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);

    auto &mem = caller->cpu->mem;
    const GuestMemoryRange request_range{ frame_buf.address(), sizeof(SceDisplayFrameBuf) };
    const uint64_t request_pin = pin_guest_memory(mem, std::span(&request_range, 1));
    if (!request_pin)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto *guest_request = Ptr<const SceDisplayFrameBuf>(frame_buf.address()).get(mem);
    if (!guest_request) {
        unpin_guest_memory(mem, request_pin);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    const SceDisplayFrameBuf request = *guest_request;
    unpin_guest_memory(mem, request_pin);
    if (request.size != sizeof(SceDisplayFrameBuf) || !request.base) {
        LOG_WARN("{}: invalid Shell framebuffer request for app {} (size={}, destination={})", export_name,
            log_hex(app_id), request.size, log_hex(request.base.address()));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    if (request.pixelformat != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8
        || !request.width || !request.height || request.width > 1920 || request.height > 1088
        || request.pitch < request.width || request.pitch > 4096) {
        LOG_WARN("{}: invalid Shell framebuffer dimensions/format for app {} ({}x{}, pitch={}, format={})",
            export_name, log_hex(app_id), request.width, request.height, request.pitch, request.pixelformat);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    }

    SceUID pid = 0;
    SceUID shell_pid = 0;
    uint32_t capture_plane = 1;
    const char *capture_selector = "explicit app ID";
    if (app_id == -5) {
        capture_selector = "selector -5 current display process";
        const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!caller_pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        shell_pid = *caller_pid;
        {
            const std::lock_guard display_lock(emuenv.display.display_info_mutex);
            pid = emuenv.display.active_display_pid;
        }
        if (pid <= 0)
            pid = shell_pid;
        if (pid != shell_pid) {
            if (const auto app = find_secondary_app_by_pid(emuenv, pid))
                capture_plane = app->status.budget_type == static_cast<SceUInt8>(AppMgrBudgetType::mini) ? 1 : 0;
        }
    } else if (app_id < 0) {
        capture_selector = "active display process";
        const std::lock_guard display_lock(emuenv.display.display_info_mutex);
        pid = emuenv.display.active_display_pid;
    } else {
        const auto app = find_secondary_app_by_id(emuenv, app_id, true);
        if (!app) {
            LOG_WARN("{}: cannot capture framebuffer for app {}: AppMgr process was not found", export_name, log_hex(app_id));
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        }
        pid = app->status.process_id;
        // Match AppMgr's plane choice: budget type 0 captures plane 1.
        capture_plane = app->status.budget_type == 0 ? 1 : 0;
    }
    if (pid <= 0) {
        LOG_WARN("{}: cannot capture framebuffer for app {}: selector '{}' chose process ID {}",
            export_name, log_hex(app_id), capture_selector, pid);
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    }

    DisplayFrameInfo frame;
    const char *frame_source = "latest process frame";
    SceUID active_display_pid = 0;
    bool latest_frame_available = false;
    bool selected_plane_available = false;
    const bool capture_primary_shell_frame = app_id == -5 && pid == shell_pid
        && emuenv.kernel.is_primary_address_space(mem);
    {
        const std::lock_guard display_lock(emuenv.display.display_info_mutex);
        active_display_pid = emuenv.display.active_display_pid;
        const auto planes = emuenv.display.process_frame_planes.find(pid);
        selected_plane_available = planes != emuenv.display.process_frame_planes.end()
            && static_cast<bool>(planes->second[capture_plane].software_pixels);
        if (app_id == -5 && selected_plane_available) {
            frame = planes->second[capture_plane];
            frame_source = "Shell SharedFb plane";
        } else if (capture_primary_shell_frame) {
            frame = emuenv.display.next_rendered_frame;
            if (!frame.base)
                frame = emuenv.display.sce_frame;
            frame.owner_pid = pid;
            latest_frame_available = static_cast<bool>(frame.software_pixels);
            frame_source = "primary Shell rendered display frame";
        } else {
            const auto process_frame = emuenv.display.process_frames.find(pid);
            latest_frame_available = process_frame != emuenv.display.process_frames.end()
                && static_cast<bool>(process_frame->second.software_pixels);
            if (latest_frame_available) {
                frame = process_frame->second;
            } else if (selected_plane_available) {
                frame = planes->second[capture_plane];
                frame_source = "budget-selected process plane";
            } else {
                LOG_WARN("{}: cannot capture framebuffer for app {} (process {}, selector '{}', plane {}): no usable frame "
                         "(latest={}, selected_plane={})",
                    export_name, log_hex(app_id), pid, capture_selector, capture_plane,
                    latest_frame_available, selected_plane_available);
                return RET_ERROR(SCE_APPMGR_ERROR_STATE);
            }
        }
    }
    if (capture_primary_shell_frame && !frame.software_pixels) {
        if (emuenv.backend_renderer == renderer::Backend::Vulkan && emuenv.renderer) {
            uint32_t rendered_width = 0;
            uint32_t rendered_height = 0;
            try {
                auto rendered_pixels = emuenv.renderer->dump_frame(emuenv.display, rendered_width, rendered_height, false);
                const uint64_t rendered_pixel_count = uint64_t(rendered_width) * rendered_height;
                if (rendered_width && rendered_height && rendered_width <= 1920 && rendered_height <= 1088
                    && rendered_pixels.size() == rendered_pixel_count) {
                    for (uint32_t &pixel : rendered_pixels)
                        pixel |= 0xFF000000;
                    auto snapshot = std::make_shared<std::vector<uint8_t>>(rendered_pixels.size() * sizeof(uint32_t));
                    std::memcpy(snapshot->data(), rendered_pixels.data(), snapshot->size());
                    frame.software_pixels = std::move(snapshot);
                    frame.image_size = { static_cast<int32_t>(rendered_width), static_cast<int32_t>(rendered_height) };
                    frame.pitch = rendered_width;
                    frame_source = "primary Shell Vulkan rendered surface";
                } else {
                    LOG_WARN("{}: Vulkan renderer returned no valid primary Shell surface ({}x{}, pixels={})",
                        export_name, rendered_width, rendered_height, rendered_pixels.size());
                    return RET_ERROR(SCE_APPMGR_ERROR_STATE);
                }
            } catch (const std::bad_alloc &) {
                LOG_ERROR("{}: out of memory while capturing the primary Shell Vulkan surface", export_name);
                return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
            }
        } else {
            if (!frame.base) {
                LOG_WARN("{}: Shell process {} has no primary display frame for selector '{}' (active display PID {})",
                    export_name, log_hex(pid), capture_selector, log_hex(active_display_pid));
                return RET_ERROR(SCE_APPMGR_ERROR_STATE);
            }
            try {
                if (!display::capture_software_frame(mem, frame)) {
                    LOG_WARN("{}: could not snapshot the primary Shell frame for process {} (base={}, size={}x{}, pitch={})",
                        export_name, log_hex(pid), log_hex(frame.base.address()), frame.image_size.x,
                        frame.image_size.y, frame.pitch);
                    return RET_ERROR(SCE_APPMGR_ERROR_STATE);
                }
            } catch (const std::bad_alloc &) {
                LOG_ERROR("{}: out of memory while snapshotting the primary Shell frame for process {}",
                    export_name, log_hex(pid));
                return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
            }
            frame_source = "primary Shell software snapshot";
        }
        latest_frame_available = true;
    }
    if (!frame.software_pixels || frame.pixelformat != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8
        || frame.image_size.x <= 0 || frame.image_size.y <= 0) {
        LOG_WARN("{}: cannot capture framebuffer for app {} (process {}, selector '{}', plane {}): selected frame is "
                 "not a valid software image (latest={}, selected_plane={}, format={}, size={}x{})",
            export_name, log_hex(app_id), pid, capture_selector, capture_plane, latest_frame_available,
            selected_plane_available, frame.pixelformat, frame.image_size.x, frame.image_size.y);
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    }
    LOG_INFO("{}: Shell framebuffer capture for app {} (selector '{}', PID {}, plane {}, source {}, latest={}, "
             "selected_plane={}, frame owner {}, active display PID {}): source {}x{}, destination {}x{} pitch={} format={} "
             "base={}, PC={}, LR={}",
        export_name, log_hex(app_id), capture_selector, log_hex(pid), capture_plane, frame_source,
        latest_frame_available, selected_plane_available, log_hex(frame.owner_pid), log_hex(active_display_pid),
        frame.image_size.x, frame.image_size.y, request.width, request.height, request.pitch, request.pixelformat,
        log_hex(request.base.address()), log_hex(caller->cpu->get_pc()), log_hex(caller->cpu->get_lr()));

    const uint64_t source_row_size = uint64_t(frame.image_size.x) * sizeof(uint32_t);
    const uint64_t source_size = source_row_size * static_cast<uint32_t>(frame.image_size.y);
    if (source_size > frame.software_pixels->size()) {
        LOG_ERROR("{}: cannot capture framebuffer for app {} (process {}): image buffer is truncated (need {}, have {})",
            export_name, log_hex(app_id), pid, source_size, frame.software_pixels->size());
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    }

    const uint32_t destination_row_size = request.width * sizeof(uint32_t);
    const uint64_t destination_stride = uint64_t(request.pitch) * sizeof(uint32_t);
    const uint64_t destination_size = uint64_t(request.height - 1) * destination_stride + destination_row_size;
    if (destination_size > std::numeric_limits<uint32_t>::max()
        || uint64_t(request.base.address()) + destination_size > (uint64_t{ 1 } << 32)) {
        LOG_WARN("{}: invalid Shell framebuffer destination range for app {} (base={}, size={})", export_name,
            log_hex(app_id), log_hex(request.base.address()), destination_size);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }

    const GuestMemoryRange destination_range{ request.base.address(), static_cast<uint32_t>(destination_size) };
    const uint64_t destination_pin = pin_guest_memory(mem, std::span(&destination_range, 1));
    if (!destination_pin) {
        LOG_WARN("{}: cannot pin Shell framebuffer destination for app {} (base={}, size={})", export_name,
            log_hex(app_id), log_hex(request.base.address()), destination_size);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    struct DestinationPinGuard {
        MemState &mem;
        uint64_t pin;
        ~DestinationPinGuard() { unpin_guest_memory(mem, pin); }
    } destination_guard{ mem, destination_pin };

    std::vector<uint8_t> row;
    try {
        row.resize(destination_row_size);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate {}-byte row for Shell framebuffer capture of app {}", export_name,
            destination_row_size, log_hex(app_id));
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }

    const auto &source = *frame.software_pixels;
    for (uint32_t y = 0; y < request.height; ++y) {
        const uint32_t source_y = static_cast<uint32_t>(uint64_t(y) * frame.image_size.y / request.height);
        for (uint32_t x = 0; x < request.width; ++x) {
            const uint32_t source_x = static_cast<uint32_t>(uint64_t(x) * frame.image_size.x / request.width);
            const size_t source_offset = (size_t(source_y) * frame.image_size.x + source_x) * sizeof(uint32_t);
            const auto *pixel = source.data() + source_offset;
            std::memcpy(row.data() + size_t(x) * sizeof(uint32_t), pixel, sizeof(uint32_t));
        }

        const uint64_t row_address = uint64_t(request.base.address()) + uint64_t(y) * destination_stride;
        if (!write_guest_memory_with_cache_invalidation(mem, static_cast<Address>(row_address), row.data(), destination_row_size)) {
            LOG_ERROR("{}: failed to write Shell framebuffer row {} for app {} at {}", export_name, y, log_hex(app_id), log_hex(row_address));
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
        }
    }
    LOG_INFO("{}: Shell framebuffer capture completed for app {} ({}x{} -> {}x{}, {} bytes)", export_name,
        log_hex(app_id), frame.image_size.x, frame.image_size.y, request.width, request.height, destination_size);
    return 0;
}

int appmgr_get_running_app_id_list(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceInt32> app_ids, SceUInt32 count) {
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_SHELL_ONLY);
    if (!app_ids)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    if (count == 0 || count > 20) {
        LOG_ERROR("Invalid running application list capacity {}", count);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot list running applications without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    std::array<SceInt32, 20> ids{};
    size_t found = 0;
    {
        const std::lock_guard lock(processes->mutex);
        for (const auto &process : processes->processes) {
            if (process->app_id && process->state == SecondaryProcess::State::started) {
                ids[found++] = process->app_id;
                if (found == count)
                    break;
            }
        }
    }
    auto &mem = thread->cpu->mem;
    const GuestMemoryRange range{ app_ids.address(), static_cast<uint32_t>(count * sizeof(SceInt32)) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("Invalid running application list destination {}", log_hex(app_ids.address()));
        return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(ids.data());
    for (size_t i = 0; i < range.size; ++i)
        *Ptr<uint8_t>(app_ids.address() + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return static_cast<int>(found);
}

int appmgr_get_pid_list_for_shell(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceUID> pid_list, SceUInt32 count) {
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_SHELL_ONLY);
    if (!pid_list)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    if (count == 0)
        return 0;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    std::array<SceUID, 20> ids{};
    size_t found = 0;
    const size_t capacity = std::min<size_t>(count, ids.size());
    ids[found++] = *caller_pid;
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot list application PIDs without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    {
        const std::lock_guard lock(processes->mutex);
        for (const auto &process : processes->processes) {
            if (found >= capacity)
                break;
            if (process->state != SecondaryProcess::State::started || process->pid == *caller_pid)
                continue;
            ids[found++] = process->pid;
        }
    }

    auto &mem = thread->cpu->mem;
    const GuestMemoryRange range{ pid_list.address(), static_cast<uint32_t>(found * sizeof(SceUID)) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin) {
        LOG_ERROR("Invalid application PID list destination {}", log_hex(pid_list.address()));
        return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(ids.data());
    for (size_t i = 0; i < range.size; ++i)
        *Ptr<uint8_t>(pid_list.address() + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return static_cast<int>(found);
}

AppMgrEvents *get_process_appmgr_events(EmuEnvState &emuenv, SceUID thread_id) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("AppMgr events: unknown thread {}", thread_id);
        return nullptr;
    }
    if (emuenv.kernel.is_primary_address_space(thread->cpu->mem))
        return emuenv.kernel.obj_store.get<AppMgrEvents>();
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (processes) {
        const std::lock_guard lock(processes->mutex);
        for (const auto &process : processes->processes) {
            if (&process->mem == &thread->cpu->mem)
                return &process->events;
        }
    }
    LOG_ERROR("AppMgr events: no process state for thread {}", thread_id);
    return nullptr;
}

SecondaryAppUtilState *find_secondary_app_util_state(EmuEnvState &emuenv, const MemState &mem) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return nullptr;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem == &mem)
            return &process->apputil;
    }
    return nullptr;
}

IOState *find_secondary_process_io(EmuEnvState &emuenv, const MemState &mem) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return nullptr;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem == &mem)
            return &process->io;
    }
    return nullptr;
}

IOState *find_process_io(EmuEnvState &emuenv, const MemState &mem) {
    return emuenv.kernel.is_primary_address_space(mem) ? &emuenv.io : find_secondary_process_io(emuenv, mem);
}

IOState *find_process_io_by_pid(EmuEnvState &emuenv, SceUID pid) {
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    if (primary && primary->pid == pid)
        return &emuenv.io;
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return nullptr;
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [pid](const auto &process) { return process->pid == pid; });
    return it == processes->processes.end() ? nullptr : &(*it)->io;
}

MemState *find_process_mem_by_pid(EmuEnvState &emuenv, SceUID pid) {
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    if (primary && primary->pid == pid)
        return &emuenv.mem;
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return nullptr;
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [pid](const auto &process) { return process->pid == pid; });
    return it == processes->processes.end() ? nullptr : &(*it)->mem;
}

NpTrophyState *find_process_trophy_state(EmuEnvState &emuenv, const MemState &mem) {
    if (emuenv.kernel.is_primary_address_space(mem))
        return &emuenv.np.trophy_state;
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return nullptr;
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (&process->mem == &mem)
            return &process->trophy_state;
    }
    return nullptr;
}

bool is_secondary_process_id(EmuEnvState &emuenv, SceUID pid) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return false;
    const std::lock_guard lock(processes->mutex);
    return std::ranges::any_of(processes->processes, [pid](const auto &process) {
        return process->app_id && process->pid == pid;
    });
}

std::expected<ProcessIoContext, SceInt32> get_process_io_context(EmuEnvState &emuenv, SceUID thread_id, const char *operation) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", operation, thread_id);
        return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID));
    }
    IOState *io = find_process_io(emuenv, thread->cpu->mem);
    if (!io) {
        LOG_ERROR("{}: no IO state for thread {}", operation, thread_id);
        return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_ERROR));
    }
    return ProcessIoContext{ thread, io };
}

std::expected<ProcessNetworkContext, SceInt32> get_process_network_context(EmuEnvState &emuenv, SceUID thread_id, const char *operation) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", operation, thread_id);
        return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID));
    }
    if (emuenv.kernel.is_primary_address_space(thread->cpu->mem))
        return ProcessNetworkContext{ thread, &emuenv.net, &emuenv.netctl };
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (processes) {
        const std::lock_guard lock(processes->mutex);
        for (const auto &process : processes->processes) {
            if (&process->mem == &thread->cpu->mem)
                return ProcessNetworkContext{ thread, &process->net, &process->netctl };
        }
    }
    LOG_ERROR("{}: no network state for thread {}", operation, thread_id);
    return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_ERROR));
}

AppMgrLaunchStatus make_appmgr_launch_status(std::string_view name, SceUID source_pid, SceUID pid, SceInt32 app_id,
    const AppMgrLaunchRequest &request) {
    AppMgrLaunchStatus status{};
    status.launch_source_process_id = source_pid;
    status.launch_source_app_id = 0x1002;
    std::copy_n(name.begin(), std::min(name.size(), sizeof(status.app_name)), status.app_name);
    status.app_id = app_id;
    status.process_id = pid;
    status.budget_type = static_cast<SceUInt8>(request.budget_type.value_or(AppMgrBudgetType::mini));
    status.launch_argument_marker = request.launch_argument_marker;
    status.infobar = request.infobar;
    status.launch_origin = static_cast<SceUInt8>(request.launch_origin);
    std::copy(request.proxy_app_name.begin(), request.proxy_app_name.end(), status.bgm_proxy_app_name);
    return status;
}

bool write_appmgr_launch_status(MemState &mem, Ptr<void> destination, const AppMgrLaunchStatus &status) {
    const GuestMemoryRange range{ destination.address(), sizeof(status) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return false;
    const auto *bytes = reinterpret_cast<const uint8_t *>(&status);
    for (size_t i = 0; i < sizeof(status); ++i)
        *Ptr<uint8_t>(destination.address() + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return true;
}

std::optional<AppMgrLaunchOption> read_appmgr_launch_option(MemState &mem, Ptr<const void> option) {
    AppMgrLaunchOption result{};
    const GuestMemoryRange range{ option.address(), sizeof(result) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return std::nullopt;
    auto *bytes = reinterpret_cast<uint8_t *>(&result);
    for (size_t i = 0; i < sizeof(result); ++i)
        bytes[i] = *Ptr<const uint8_t>(option.address() + static_cast<Address>(i)).get(mem);
    unpin_guest_memory(mem, pin);
    return result;
}

bool appmgr_is_basic_app_launch(std::string_view path, std::string_view device, std::string_view title_id) {
    return !title_id.empty() && title_id.size() <= 32
        && std::ranges::all_of(title_id, [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
           })
        && path == std::string(device) + ":app/" + std::string(title_id) + "/eboot.bin";
}

std::optional<AppMgrLaunchAppByPathArgs> read_appmgr_launch_path_args(const MemState &mem, Ptr<const AppMgrLaunchAppByPathArgs> arguments) {
    if (!arguments || !is_valid_addr_len(mem, arguments.address(), sizeof(AppMgrLaunchAppByPathArgs)))
        return std::nullopt;

    AppMgrLaunchAppByPathArgs args{};
    auto *bytes = reinterpret_cast<uint8_t *>(&args);
    for (size_t i = 0; i < sizeof(args); ++i)
        bytes[i] = *Ptr<const uint8_t>(arguments.address() + static_cast<Address>(i)).get(mem);
    return args;
}

static void write_mount_point(MemState &mem, Ptr<char> output, std::string_view mount_point) {
    for (Address i = 0; i < 16; ++i)
        *Ptr<char>(output.address() + i).get(mem) = i < mount_point.size() ? mount_point[i] : '\0';
}

static SceUID get_appmgr_caller_process_id(EmuEnvState &emuenv, SceUID thread_id) {
    return emuenv.kernel.get_thread_process_id(thread_id).value_or(0);
}

int appmgr_app_data_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<char> mount_point,
    const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: AppDataMount requested by process {} thread {} mount_id {}", export_name, process_id, thread_id, log_hex(mount_id));
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!mount_point)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!is_writable_addr_len(mem, mount_point.address(), 16))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string source_path;
    std::string fixed_mount_point;
    switch (mount_id) {
    case 0x64:
        source_path = "ux0:picture";
        fixed_mount_point = "photo0:";
        break;
    case 0x65:
    case 0x66:
    case 0x67:
        if (io.device_paths.user_id.empty())
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
        source_path = "ur0:user/" + io.device_paths.user_id + (mount_id == 0x65 ? "/psnfriend" : mount_id == 0x66 ? "/psnmsg"
                                                                                                                  : "/near");
        break;
    case 0x69:
        source_path = "ux0:music";
        fixed_mount_point = "music0:";
        break;
    case 0x6C:
        source_path = "ux0:calendar";
        break;
    case 0x6D:
        source_path = "ux0:video";
        fixed_mount_point = "video0:";
        break;
    case 0x6F:
        source_path = "tm0:nphome";
        break;
    case 0x70:
        source_path = "ux0:book";
        break;
    default: {
        const std::array<char, 16> empty{};
        if (!copy_to_guest(mem, mount_point.address(), empty.data(), empty.size()))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    }
    const fs::path directory = expand_path(io, source_path.c_str(), emuenv.vita_fs_path);
    if (directory.empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        LOG_ERROR("Cannot prepare app data directory '{}': {}", source_path, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }
    std::string mounted_path;
    const int result = vfs::mount_app_data(io, directory, io.title_id, fixed_mount_point, mounted_path);
    if (result != 0)
        return RET_ERROR(result);
    std::array<char, 16> name{};
    if (mounted_path.size() >= name.size()) {
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("Cannot release oversized app data mount '{}'", mounted_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    mounted_path.copy(name.data(), name.size() - 1);
    if (!copy_to_guest(mem, mount_point.address(), name.data(), name.size())) {
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("Cannot release app data mount '{}' after output failure", mounted_path);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    LOG_INFO("{}: AppDataMount mounted type {} at '{}' for process {} thread {}", export_name,
        log_hex(mount_id), mounted_path, process_id, thread_id);
    return 0;
}

int appmgr_app_data_mount_by_id(EmuEnvState &emuenv, int mount_id, Ptr<const char> id, Ptr<char> mount_point, const char *export_name) {
    const auto process_identity = emuenv.kernel.get_process_identity(emuenv.mem);
    const SceUID process_id = process_identity ? process_identity->pid : 0;
    LOG_INFO("{}: AppDataMountById requested by process {} mount_id {}", export_name, process_id, log_hex(mount_id));
    if (mount_id != 0x6e) {
        LOG_WARN("Unsupported AppDataMountById type {}", log_hex(mount_id));
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    std::string title_id;
    if (!read_mount_string(emuenv.mem, id, 32, title_id) || title_id.empty() || !valid_mount_output(emuenv.mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const bool new_appmeta = title_id == "new";
    std::string mounted_path;
    if (!vfs::mount_writable_appmeta(emuenv.io, emuenv.vita_fs_path, title_id, mounted_path)) {
        LOG_WARN("Cannot mount appmeta for '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (mounted_path.size() >= 16 || (!new_appmeta && !valid_mount_sfo(emuenv, emuenv.io, mounted_path, "/param.sfo", title_id, export_name))) {
        LOG_WARN("Invalid or encrypted appmeta SFO for '{}'", title_id);
        LOG_INFO("{}: AppDataMountById rollback unmount process {} mount '{}'", export_name, process_id, mounted_path);
        if (!vfs::unmount_app_data(emuenv.io, mounted_path))
            LOG_ERROR("{}: Failed to release rejected appmeta mount '{}' for process {}", export_name, mounted_path, process_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    write_mount_point(emuenv.mem, mount_point, mounted_path);
    LOG_INFO("{}: AppDataMountById mounted appmeta for '{}' at '{}' in process {}", export_name, title_id, mounted_path, process_id);
    return 0;
}

static int prepare_install_pfs_directory(const fs::path &directory, std::span<const uint8_t> keystone,
    const char *export_name) {
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        LOG_ERROR("{}: Cannot create install directory '{}': {}", export_name, directory, error.message());
        return SCE_ERROR_ERRNO_EIO;
    }

    const fs::path pfs_directory = directory / "sce_pfs";
    const fs::path sys_directory = directory / "sce_sys";
    const auto get_directory_status = [](const fs::path &path, fs::file_status &status) {
        std::error_code status_error;
        status = fs::symlink_status(path, status_error);
        if (status_error == std::errc::no_such_file_or_directory) {
            status = fs::file_status(fs::file_type::not_found);
            return true;
        }
        return !status_error && (!fs::exists(status) || fs::is_directory(status));
    };
    fs::file_status pfs_status;
    fs::file_status sys_status;
    if (!get_directory_status(pfs_directory, pfs_status) || !get_directory_status(sys_directory, sys_status)) {
        LOG_ERROR("{}: Invalid PFS metadata directory under '{}'", export_name, directory);
        return SCE_ERROR_ERRNO_EIO;
    }
    if (fs::exists(pfs_status) || fs::exists(sys_status))
        return 0;

    if (!fs::create_directory(pfs_directory, error) || error) {
        LOG_ERROR("{}: Cannot create PFS metadata directory '{}': {}", export_name, pfs_directory, error.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    if (!fs::create_directory(sys_directory, error) || error) {
        LOG_ERROR("{}: Cannot create system metadata directory '{}': {}", export_name, sys_directory,
            error.message());
        std::error_code cleanup_error;
        fs::remove(pfs_directory, cleanup_error);
        if (cleanup_error)
            LOG_ERROR("{}: Cannot clean up incomplete PFS directory '{}': {}", export_name, pfs_directory,
                cleanup_error.message());
        return SCE_ERROR_ERRNO_EIO;
    }

    const fs::path keystone_path = sys_directory / "keystone";
    std::ofstream keystone_file(keystone_path, std::ios::binary | std::ios::trunc);
    if (!keystone_file
        || !keystone_file.write(reinterpret_cast<const char *>(keystone.data()),
            static_cast<std::streamsize>(keystone.size()))) {
        LOG_ERROR("{}: Cannot write install Keystone '{}'", export_name, keystone_path);
        keystone_file.close();
        std::error_code cleanup_error;
        fs::remove(keystone_path, cleanup_error);
        cleanup_error.clear();
        fs::remove(sys_directory, cleanup_error);
        cleanup_error.clear();
        fs::remove(pfs_directory, cleanup_error);
        if (cleanup_error)
            LOG_ERROR("{}: Cannot clean up incomplete PFS directory '{}': {}", export_name, directory,
                cleanup_error.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    LOG_INFO("{}: Initialized install PFS directory '{}'", export_name, directory);
    return 0;
}

int appmgr_install_dir_mount(EmuEnvState &emuenv, SceUID thread_id, unsigned int mount_id,
    Ptr<const char> title_id_ptr, Ptr<const void> keystone_ptr, Ptr<char> mount_point, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: InstallDirMount requested by process {} thread {} mount_id {}", export_name, process_id,
        thread_id, mount_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());

    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (mount_id < 500 || mount_id > 505 || !valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);

    std::string title_id;
    const bool title_mount = mount_id <= 503;
    if (title_mount) {
        if (!read_mount_string(mem, title_id_ptr, 9, title_id)
            || title_id.size() != 9
            || !std::ranges::all_of(title_id.begin(), title_id.begin() + 4,
                [](unsigned char ch) { return ch >= 'A' && ch <= 'Z'; })
            || !std::ranges::all_of(title_id.begin() + 4, title_id.end(),
                [](unsigned char ch) { return ch >= '0' && ch <= '9'; }))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_TITLE_ID);
    }

    const bool needs_keystone = mount_id == 500 || mount_id == 501 || mount_id == 504 || mount_id == 505;
    std::array<SceUInt8, 0x60> supplied_keystone{};
    if (needs_keystone) {
        if (!keystone_ptr || !is_valid_addr_len(mem, keystone_ptr.address(), supplied_keystone.size())
            || !read_guest_memory(mem, keystone_ptr.address(), supplied_keystone.data(), supplied_keystone.size()))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }

    std::string source_path;
    switch (mount_id) {
    case 500:
        source_path = "grw0:addcont/" + title_id;
        break;
    case 501:
        source_path = "ux0:addcont/" + title_id;
        break;
    case 502:
        source_path = "grw0:patch/" + title_id;
        break;
    case 503:
        source_path = "ux0:patch/" + title_id;
        break;
    case 504:
    case 505:
        if (io.user_id.empty() || !fs_utils::is_plain_component(io.user_id))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        source_path = "ux0:user/" + io.user_id + (mount_id == 504 ? "/savedata_vc" : "/_temp_savedata_vc");
        break;
    default:
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }

    const fs::path directory = expand_path(io, source_path.c_str(), emuenv.vita_fs_path);
    if (directory.empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);

    if (needs_keystone) {
        std::lock_guard lock(io.appmeta_mutex);
        const int prepare_result = prepare_install_pfs_directory(directory, supplied_keystone, export_name);
        if (prepare_result != 0)
            return RET_ERROR(prepare_result);
    } else {
        std::error_code error;
        fs::create_directories(directory, error);
        if (error) {
            LOG_ERROR("{}: Cannot prepare install directory '{}': {}", export_name, source_path, error.message());
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }
    }

    std::string mounted_path;
    const int mount_result = vfs::mount_app_data(io, directory, io.title_id, {}, mounted_path);
    if (mount_result != 0) {
        LOG_WARN("{}: Cannot mount install directory '{}' (result {})", export_name, source_path,
            log_hex(mount_result));
        return RET_ERROR(mount_result);
    }

    const auto reject_mount = [&](int error) {
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("{}: Failed to roll back install directory mount '{}'", export_name, mounted_path);
        return error;
    };
    if (mounted_path.size() >= 16)
        return RET_ERROR(reject_mount(SCE_APPMGR_ERROR_BUFFER_TOO_SMALL));

    if (mount_id == 500 || mount_id == 501) {
        vfs::FileBuffer mounted_keystone;
        int keystone_open_error = 0;
        const std::string keystone_path = mounted_path + "/sce_sys/keystone";
        if (!read_file_to_buffer(io, keystone_path.c_str(), emuenv.vita_fs_path, mounted_keystone,
                export_name, supplied_keystone.size(), &keystone_open_error))
            return RET_ERROR(reject_mount(keystone_open_error < 0 ? keystone_open_error : SCE_ERROR_ERRNO_EIO));
        if (mounted_keystone.size() != supplied_keystone.size()
            || !std::equal(supplied_keystone.begin(), supplied_keystone.end(), mounted_keystone.begin()))
            return RET_ERROR(reject_mount(SCE_APPMGR_ERROR_PASSCODE_MISMATCH));
    }

    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("{}: Mounted install directory '{}' at '{}' for process {} thread {}", export_name, source_path,
        mounted_path, process_id, thread_id);
    return 0;
}

int appmgr_check_rif(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<AppmgrLicenseInfo> info,
    const char *export_name) {
    constexpr size_t info_size = sizeof(AppmgrLicenseInfo);
    if (!path || !info)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (info.address() > std::numeric_limits<Address>::max() - (info_size - 1))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    for (size_t i = 0; i < info_size; ++i) {
        if (!Ptr<uint8_t>(info.address() + i).valid(mem))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    std::memset(info.get(mem), 0, info_size);
    std::string app_path;
    if (!read_mount_string(mem, path, 0x123, app_path))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (app_path.empty()) {
        const int result = RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
        LOG_INFO("{} returned {} for an empty app path", export_name, log_hex(result));
        return result;
    }

    std::replace(app_path.begin(), app_path.end(), '\\', '/');
    if (app_path.starts_with("ux0:/") || app_path.starts_with("vs0:/") || app_path.starts_with("pd0:/"))
        app_path.erase(4, 1);
    while (app_path.size() > 8 && app_path.ends_with('/'))
        app_path.pop_back();
    const bool ux0_app = app_path.starts_with("ux0:app/");
    const bool vs0_app = app_path.starts_with("vs0:app/");
    const bool pd0_app = app_path.starts_with("pd0:app/");
    if (!ux0_app && !vs0_app && !pd0_app) {
        LOG_WARN("{} received unsupported app path '{}'", export_name, app_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
    }

    IOState *io = find_process_io(emuenv, mem);
    if (!io)
        return RET_ERROR(SCE_APPMGR_ERROR_PROCESS_NOT_FOUND);
    const fs::path app_directory = expand_path(*io, app_path.c_str(), emuenv.vita_fs_path);
    const std::string title_id = app_directory.filename().string();
    if (app_directory.empty() || title_id.empty())
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);

    std::string sfo_path = app_path;
    while (sfo_path.ends_with('/'))
        sfo_path.pop_back();
    sfo_path += "/sce_sys/param.sfo";
    vfs::FileBuffer sfo_buffer;
    sfo::SfoAppInfo app_info;
    if (!read_file_to_buffer(*io, sfo_path.c_str(), emuenv.vita_fs_path, sfo_buffer, export_name)
        || !sfo::get_param_info(app_info, sfo_buffer, emuenv.cfg.sys_lang)
        || app_info.app_title_id != title_id) {
        LOG_WARN("{} could not read valid application metadata for '{}'", export_name, title_id);
        return RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
    }

    const std::string &content_id = app_info.app_content_id;
    if (content_id.size() != 36
        || !std::ranges::all_of(content_id, [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
           })) {
        info.get(mem)->lic_exp_time = 0x7FFFFFFFFFFFFFFFULL;
        LOG_INFO("{} found no RIF content ID for '{}'; treating it as license-free software", export_name, title_id);
        return 0;
    }

    const char *app_mount = ux0_app ? "ux0" : (vs0_app ? "vs0" : "pd0");
    const auto license_directory = emuenv.vita_fs_path / app_mount / "license" / "app" / title_id;
    const auto license_path = find_license_for_content_id(license_directory, content_id);
    if (!license_path) {
        const int result = RET_ERROR(SCE_APPMGR_ERROR_LICENSE_NOT_FOUND);
        LOG_INFO("{} found no RIF for '{}' ({}): {}", export_name, title_id, content_id, log_hex(result));
        return result;
    }

    SceNpDrmLicense license{};
    if (!open_license(*license_path, license)) {
        LOG_WARN("{} could not read RIF '{}'", export_name, *license_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
    }
    static_assert(sizeof(license) == 0x200);

    const GuestStackAlloc rif_block(*caller->cpu, sizeof(license));
    const GuestStackAlloc options_block(*caller->cpu, sizeof(NpDrmGetRifInfoOpt));
    if (!write_guest_memory(mem, rif_block.address(), &license, sizeof(license)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const NpDrmGetRifInfoOpt options{
        Ptr<char>(info.address() + offsetof(AppmgrLicenseInfo, content_id)),
        Ptr<SceUInt64>(info.address() + offsetof(AppmgrLicenseInfo, account_id)),
        Ptr<SceInt32>(info.address() + offsetof(AppmgrLicenseInfo, license_version)),
        Ptr<SceInt32>(info.address() + offsetof(AppmgrLicenseInfo, license_flags)),
        Ptr<SceInt32>(info.address() + offsetof(AppmgrLicenseInfo, flags)),
        Ptr<SceUInt32>(info.address() + offsetof(AppmgrLicenseInfo, sku_flags)),
        Ptr<SceUInt64>(info.address() + offsetof(AppmgrLicenseInfo, lic_start_time)),
        Ptr<SceUInt64>(info.address() + offsetof(AppmgrLicenseInfo, lic_exp_time)),
        Ptr<SceUInt64>(info.address() + offsetof(AppmgrLicenseInfo, flags2)),
    };
    if (!write_guest_memory(mem, options_block.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const int rif_result = CALL_EXPORT(_sceNpDrmGetRifInfo,
        Ptr<const void>(rif_block.address()), static_cast<SceUInt32>(sizeof(license)), 1,
        Ptr<const NpDrmGetRifInfoOpt>(options_block.address()));
    AppmgrLicenseInfo license_info{};
    if (!read_guest_memory(mem, info.address(), &license_info, sizeof(license_info)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (rif_result < 0) {
        LOG_INFO("{} rejected RIF with result {}", export_name, log_hex(rif_result));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
    }

    LOG_INFO("{} loaded RIF for '{}' from '{}'", export_name, title_id, *license_path);
    LOG_INFO("{}: _sceNpDrmGetRifInfo returned start={} expiry={} flags={}", export_name,
        license_info.lic_start_time, license_info.lic_exp_time, log_hex(license_info.flags));

    const GuestStackAlloc tick_block(*caller->cpu, sizeof(SceUInt64));
    const int tick_result = CALL_EXPORT(_sceRtcGetCurrentTick, Ptr<SceRtcTick>(tick_block.address()));
    if (tick_result < 0) {
        return (license_info.flags & 2) == 0 && license_info.lic_exp_time == 0x7FFFFFFFFFFFFFFFULL
            ? 0
            : tick_result;
    }

    SceUInt64 current_tick = 0;
    if (!read_guest_memory(mem, tick_block.address(), &current_tick, sizeof(current_tick)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (current_tick < license_info.lic_start_time)
        return RET_ERROR(SCE_APPMGR_ERROR_LICENSE_NOT_STARTED);
    if (license_info.lic_exp_time < current_tick)
        LOG_ERROR("{}: RIF for '{}' has expired (current tick {} > expiry {})", export_name, title_id, current_tick,
            license_info.lic_exp_time);
    //    return RET_ERROR(SCE_APPMGR_ERROR_LICENSE_EXPIRED);
    return 0;
}

static bool is_theme_content_id(const std::string &content_id) {
    const auto is_alphanumeric = [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    };
    return content_id.size() == 26 && content_id[9] == '-'
        && std::all_of(content_id.begin(), content_id.begin() + 9, is_alphanumeric)
        && std::all_of(content_id.begin() + 10, content_id.end(), is_alphanumeric);
}

static bool is_safe_ux0_theme_path(const std::string &path) {
    if (!path.starts_with("ux0:") || path.size() <= 4 || path[4] == '/' || path.back() == '/'
        || path.find('\\') != std::string::npos
        || path.find(':', 4) != std::string::npos)
        return false;

    size_t component_start = 4;
    while (component_start < path.size()) {
        const auto component_end = path.find('/', component_start);
        const auto component = path.substr(component_start, component_end == std::string::npos ? std::string::npos : component_end - component_start);
        if (component.empty() || component == "." || component == "..")
            return false;
        if (component_end == std::string::npos)
            break;
        component_start = component_end + 1;
    }
    return true;
}

static bool is_within_ux0_root(const fs::path &ux0_root, const fs::path &source) {
    const auto relative = source.lexically_normal().lexically_relative(ux0_root.lexically_normal());
    if (relative.empty() || relative.is_absolute() || *relative.begin() == ".."
        || !fs_utils::is_plain_component(ux0_root))
        return false;
    auto current = ux0_root;
    for (const auto &component : relative) {
        if (component.empty() || component == "." || component == "..")
            return false;
        current /= component;
        if (!fs_utils::is_plain_component(current))
            return false;
    }
    return true;
}

static bool is_bgdl_patch_path_for_title(const std::string &path, const std::string &title_id) {
    constexpr char prefix[] = "ux0:bgdl/t/";
    if (!path.starts_with(prefix))
        return false;

    const auto task_start = sizeof(prefix) - 1;
    const auto task_end = path.find('/', task_start);
    if (task_end == std::string::npos)
        return false;
    const auto title_start = task_end + 1;
    const auto title_end = path.find('/', title_start);
    if (title_end == std::string::npos || path.find('/', title_end + 1) != std::string::npos)
        return false;

    const auto task_id = path.substr(task_start, task_end - task_start);
    const auto path_title_id = path.substr(title_start, title_end - title_start);
    const auto patch_version = path.substr(title_end + 1);
    return task_id.size() == 8 && std::all_of(task_id.begin(), task_id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    }) && path_title_id == title_id
        && patch_version.size() == 4 && std::all_of(patch_version.begin(), patch_version.end(), [](char c) { return c >= '0' && c <= '9'; });
}

static std::optional<std::array<uint8_t, 16>> get_native_rif_key(
    EmuEnvState &emuenv, ThreadState &caller, const SceNpDrmLicense &license, const char *export_name, SceInt32 &error) {
    constexpr uint32_t rif_key_nid = 0x723322B5;
    MemState &mem = caller.cpu->mem;
    Address entry = 0;
    {
        const std::lock_guard lock(emuenv.kernel.mutex);
        for (const auto &[_, module] : emuenv.kernel.loaded_modules) {
            if (!module) {
                LOG_WARN("{}: Skipping null loaded-module entry during NPDRM export lookup", export_name);
                continue;
            }
            if (module->address_space != &mem)
                continue;
            entry = find_module_export(mem, *module, rif_key_nid);
            if (entry)
                break;
        }
    }
    if (!entry) {
        LOG_ERROR("{}: NPDRM LLE export 0x{:08X} is not loaded in the caller's process", export_name, rif_key_nid);
        error = SCE_KERNEL_ERROR_ERROR;
        return std::nullopt;
    }

    const GuestStackAlloc block(*caller.cpu, sizeof(license) + 16);
    const Address key_address = block.address() + sizeof(license);
    if (!write_guest_memory(mem, block.address(), &license, sizeof(license))) {
        LOG_ERROR("{}: cannot stage RIF for the NPDRM LLE call", export_name);
        error = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
        return std::nullopt;
    }
    LOG_DEBUG("{}: NPDRM LLE RIF-key export staged at guest address {}", export_name, log_hex(block.address()));
    const auto result = caller.call_guest(entry, { block.address(), key_address, 0, 0, 0, 0 });
    LOG_DEBUG("{}: NPDRM LLE guest call completed (returned={})", export_name, result.has_value());
    if (!result) {
        LOG_ERROR("{}: NPDRM LLE RIF-key export did not return", export_name);
        error = SCE_KERNEL_ERROR_ERROR;
        return std::nullopt;
    }
    error = static_cast<SceInt32>(*result);
    LOG_INFO("{}: NPDRM LLE RIF-key export returned {}", export_name, log_hex(error));
    if (error < 0) {
        LOG_ERROR("{}: NPDRM LLE RIF-key export failed with {}", export_name, log_hex(error));
        return std::nullopt;
    }

    std::array<uint8_t, 16> key{};
    if (!read_guest_memory(mem, key_address, key.data(), key.size())) {
        LOG_ERROR("{}: cannot read the NPDRM LLE klicensee", export_name);
        error = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
        return std::nullopt;
    }
    LOG_DEBUG("{}: NPDRM LLE RIF-key export succeeded", export_name);
    return key;
}

int appmgr_game_data_mount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> appPath, Ptr<const char> patchPath,
    Ptr<const char> rifPath, Ptr<const AppmgrDataMountArguments> user_arguments, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: GameDataMount requested by process {} thread {}", export_name, process_id, thread_id);
    const auto context = get_process_io_context(emuenv, thread_id, "GameDataMount");
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!user_arguments || user_arguments.address() > std::numeric_limits<Address>::max() - (sizeof(AppmgrDataMountArguments) - 1))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    for (Address i = 0; i < sizeof(AppmgrDataMountArguments); ++i) {
        if (!Ptr<uint8_t>(user_arguments.address() + i).valid(mem))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    const auto *arguments = user_arguments.get(mem);
    if (!arguments)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const Ptr<char> mountPoint = arguments->mountPoint;
    std::string app_path;
    std::string patch_path;
    std::string rif_path;
    if (!read_mount_string(mem, appPath, 0x123, app_path) || !valid_mount_output(mem, mountPoint)
        || (patchPath && !read_mount_string(mem, patchPath, 0x123, patch_path))
        || (rifPath && !read_mount_string(mem, rifPath, 0x123, rif_path)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (app_path.starts_with("ux0:/") || app_path.starts_with("pd0:/"))
        app_path.erase(4, 1);
    if (patch_path.starts_with("ux0:/"))
        patch_path.erase(4, 1);
    const auto license_device_separator = rif_path.find(":/");
    if (license_device_separator != std::string::npos)
        rif_path.erase(license_device_separator + 1, 1);
    if (rifPath && rif_path.empty()) {
        LOG_WARN("GameDataMount received an empty explicit license path");
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    if (app_path.empty()) {
        LOG_WARN("GameDataMount app path is empty");
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
    }
    const bool user_app = app_path.starts_with("ux0:");
    const bool firmware_app = app_path.starts_with("pd0:");
    if (!user_app && !firmware_app) {
        LOG_WARN("Unsupported GameDataMount app path '{}'", app_path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    fs::path app_directory = expand_path(io, app_path.c_str(), emuenv.vita_fs_path);
    if (app_directory.empty()) {
        LOG_WARN("Cannot resolve GameDataMount app path '{}'", app_path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    const auto title_id = app_directory.filename().string();
    if (title_id.empty()) {
        LOG_WARN("GameDataMount app path '{}' has no title directory", app_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
    }

    std::string sfo_path = app_path;
    while (sfo_path.ends_with('/'))
        sfo_path.pop_back();
    sfo_path += "/sce_sys/param.sfo";
    vfs::FileBuffer sfo_buffer;
    sfo::SfoAppInfo app_info;
    if (!read_file_to_buffer(io, sfo_path.c_str(), emuenv.vita_fs_path, sfo_buffer, export_name)
        || !sfo::get_param_info(app_info, sfo_buffer, emuenv.cfg.sys_lang)
        || app_info.app_title_id != title_id) {
        LOG_WARN("{} could not read valid application metadata for '{}'", export_name, title_id);
        return RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
    }
    const std::string content_id = app_info.app_content_id;

    bool bgdl_patch = false;
    if (user_app && patchPath && patch_path != "ux0:patch/" + title_id) {
        if (!is_bgdl_patch_path_for_title(patch_path, title_id)) {
            LOG_WARN("Unsupported GameDataMount patch '{}'", patch_path);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
        }
        bgdl_patch = true;
    }
    if (firmware_app && !patch_path.empty()) {
        LOG_WARN("GameDataMount does not support patches for firmware app '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    fs::path patch_directory;
    if (bgdl_patch) {
        patch_directory = expand_path(io, patch_path.c_str(), emuenv.vita_fs_path);
        if (patch_directory.empty()) {
            LOG_WARN("Cannot resolve staged GameDataMount patch '{}'", patch_path);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
    }
    fs::path license_file;
    if (rifPath) {
        license_file = expand_path(io, rif_path.c_str(), emuenv.vita_fs_path);
        std::error_code error;
        if (license_file.empty()) {
            LOG_WARN("Cannot resolve explicit GameDataMount RIF '{}' for '{}'", rif_path, title_id);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        const auto license_status = fs::symlink_status(license_file, error);
        if (error || !fs::is_regular_file(license_status)) {
            LOG_WARN("Cannot use explicit GameDataMount RIF '{}' for '{}': {}", rif_path, title_id,
                error ? error.message() : "not a regular file");
            return RET_ERROR(error == std::errc::permission_denied
                    ? SCE_ERROR_ERRNO_EACCES
                    : SCE_ERROR_ERRNO_ENOENT);
        }
    } else if (content_id.size() == 36) {
        const auto license_root = emuenv.vita_fs_path / (firmware_app ? "pd0" : "ux0") / "license";
        const auto find_license = [&](const fs::path &directory) {
            const auto result = find_license_for_content_id(directory, content_id);
            if (result)
                LOG_INFO("{} find_license_for_content_id('{}', '{}') found '{}'", export_name, directory, content_id, *result);
            else
                LOG_INFO("{} find_license_for_content_id('{}', '{}') found no RIF", export_name, directory, content_id);
            return result.value_or(fs::path{});
        };
        license_file = find_license(license_root / "app" / title_id);
    }

    std::optional<std::array<uint8_t, 16>> license_key;
    if (!license_file.empty() && content_id.size() == 36) {
        SceNpDrmLicense license{};
        if (!open_license(license_file, license)) {
            LOG_WARN("{} could not read RIF '{}'", export_name, license_file);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
        }
        const auto end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
        if (std::string_view(std::begin(license.content_id), end) != content_id) {
            LOG_WARN("{} RIF '{}' does not match content ID '{}'", export_name, license_file, content_id);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
        }
        LOG_INFO("{} using RIF '{}' (CONTENT_ID='{}', drmType={}, licenseType={})", export_name, license_file,
            content_id, byte_swap(license.license_flags) & 0xFF, byte_swap(license.license_type));
        if ((byte_swap(license.license_flags) & 0xFF) == 13 && !is_no_npdrm_fake_aid(license.account_id)) {
            SceInt32 npdrm_error = SCE_KERNEL_ERROR_ERROR;
            license_key = get_native_rif_key(emuenv, *context->thread, license, export_name, npdrm_error);
            if (!license_key)
                return RET_ERROR(npdrm_error);
            LOG_INFO("{} obtained the NPDRM klicensee for '{}'", export_name, content_id);
        }
    }

    std::string mounted_path;
    const bool mounted = vfs::mount_readonly_game_data(io, app_directory, title_id, bool(patchPath), mounted_path,
        patch_directory, license_file, content_id, license_key);
    if (!mounted) {
        LOG_WARN("Cannot mount game data for '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (!valid_mount_sfo(emuenv, io, mounted_path, "/sce_sys/param.sfo", title_id, export_name)) {
        LOG_WARN("Invalid or encrypted game data SFO for '{}'", title_id);
        LOG_INFO("{}: GameDataMount rollback unmount process {} thread {} mount '{}'", export_name,
            process_id, thread_id, mounted_path);
        if (!vfs::unmount_game_data(io, mounted_path))
            LOG_ERROR("{}: Failed to release rejected game data mount '{}' for process {} thread {}", export_name,
                mounted_path, process_id, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    write_mount_point(mem, mountPoint, mounted_path);
    LOG_INFO("{}: GameDataMount mounted '{}' at '{}' for process {} thread {} in read-only mode",
        export_name, title_id, mounted_path, process_id, thread_id);
    return 0;
}

int appmgr_drm_mount(EmuEnvState &emuenv, SceUID thread_id, const SceAppMgrDrmOpenParam *param, bool mount,
    const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    if (!param || param->size != sizeof(*param)
        || !std::memchr(param->dir_name, '\0', sizeof(param->dir_name))
        || !std::memchr(param->mount_point, '\0', sizeof(param->mount_point)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, mount ? "DrmOpen" : "DrmClose");
    if (!context)
        return RET_ERROR(context.error());
    const int result = mount ? vfs::mount_addcont(*context->io, emuenv.vita_fs_path, param->mount_point, param->dir_name)
                             : vfs::unmount_addcont(*context->io, param->mount_point, param->dir_name);
    if (result < 0) {
        LOG_WARN("{}: {} addcont mount '{}' entitlement '{}' failed for process {} thread {}: {}", export_name,
            mount ? "Mount" : "Unmount", param->mount_point, param->dir_name, process_id, thread_id, log_hex(result));
    } else {
        LOG_TRACE("{}: {} addcont mount '{}' entitlement '{}' succeeded for process {} thread {}", export_name,
            mount ? "Mounted" : "Unmounted", param->mount_point, param->dir_name, process_id, thread_id);
    }
    return result;
}

SceInt32 appmgr_mms_mount(SceInt32 id, char *mount_point, const char *export_name) {
    if (!mount_point)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    switch (id) {
    case 0x190:
        std::strcpy(mount_point, "ux0:mms/photo");
        break;
    case 0x191:
        std::strcpy(mount_point, "ux0:mms/music");
        break;
    case 0x192:
        std::strcpy(mount_point, "ux0:mms/video");
        break;
    default:
        LOG_ERROR("Unknown id: {}", log_hex(id));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    LOG_WARN("{} uses a fixed legacy MMS redirection", export_name);
    return 0;
}

int appmgr_theme_data_mount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> content_id_ptr,
    Ptr<const char> theme_path_ptr, Ptr<const char> rif_path_ptr,
    Ptr<const AppmgrDataMountArguments> user_arguments, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: ThemeDataMount requested by process {} thread {}", export_name, process_id, thread_id);
    const auto context = get_process_io_context(emuenv, thread_id, "ThemeDataMount");
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!user_arguments || user_arguments.address() > std::numeric_limits<Address>::max() - (sizeof(AppmgrDataMountArguments) - 1))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    for (Address i = 0; i < sizeof(AppmgrDataMountArguments); ++i) {
        if (!Ptr<uint8_t>(user_arguments.address() + i).valid(mem))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    const auto *arguments = user_arguments.get(mem);
    if (!arguments)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const Ptr<char> mount_point = arguments->mountPoint;
    std::string content_id;
    if (!read_mount_string(mem, content_id_ptr, 0x7f, content_id) || !valid_mount_output(mem, mount_point)
        || !is_theme_content_id(content_id))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    std::string resolved_theme_path;
    if (theme_path_ptr) {
        std::string theme_path;
        if (!read_mount_string(mem, theme_path_ptr, 0x123, theme_path))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        if (theme_path.starts_with("ux0:/"))
            theme_path.erase(4, 1);
        if (!is_safe_ux0_theme_path(theme_path))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        resolved_theme_path = std::move(theme_path);
    }
    const auto resolved_directory = vfs::theme_directory_path(emuenv.vita_fs_path, content_id);
    if (!theme_path_ptr && !resolved_directory) {
        LOG_WARN("Invalid theme content ID '{}'", content_id);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    fs::path license_file;
    if (rif_path_ptr) {
        std::string rif_path;
        if (!read_mount_string(mem, rif_path_ptr, 0x123, rif_path))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        if (rif_path.starts_with("ur0:/"))
            rif_path.erase(4, 1);
        if (rif_path != "ur0:temp/rif/work.bin") {
            LOG_WARN("Unsupported ThemeDataMount license path '{}' for '{}'", rif_path, content_id);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
        }
        license_file = emuenv.vita_fs_path / "ur0" / "temp" / "rif" / "work.bin";
    }
    const auto installed_license = vfs::find_theme_license(emuenv.vita_fs_path, content_id);
    if (installed_license) {
        license_file = *installed_license;
        LOG_INFO("Using installed theme license '{}' for '{}'", license_file, content_id);
    } else if (license_file.empty()) {
        LOG_WARN("No installed license matches theme content ID '{}'", content_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    } else {
        LOG_WARN("No installed license matches theme content ID '{}'; using supplied fallback '{}'", content_id, license_file);
    }
    std::string mounted_path;
    bool is_protected = false;
    const auto ux0_root = emuenv.vita_fs_path / "ux0";
    auto directory = theme_path_ptr
        ? expand_path(io, resolved_theme_path.c_str(), emuenv.vita_fs_path)
        : *resolved_directory;
    if (directory.empty() || !is_within_ux0_root(ux0_root, directory))
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    if (!theme_path_ptr) {
        std::error_code directory_error;
        const auto status = fs::symlink_status(directory, directory_error);
        if (directory_error && directory_error != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect theme directory '{}': {}", directory, directory_error.message());
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
        if (directory_error || !fs::is_directory(status)) {
            LOG_WARN("No theme directory matches content ID '{}' at '{}'", content_id, directory);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
    }
    if (!vfs::mount_theme_data(io, directory, mounted_path, is_protected, license_file,
            theme_path_ptr ? content_id : std::string{})) {
        LOG_WARN("Cannot mount theme data for '{}'", content_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("{}: ThemeDataMount mounted content '{}' at '{}' for process {} thread {}",
        export_name, content_id, mounted_path, process_id, thread_id);
    return 0;
}

int appmgr_trophy_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, SceUID process_id,
    Ptr<char> mount_point, const char *export_name) {
    const SceUID caller_process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: TrophyMount requested by process {} thread {} mount_id {} source_process {}",
        export_name, caller_process_id, thread_id, log_hex(mount_id), process_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (mount_id != 0x12C && mount_id != 0x12E)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const bool source_mount = mount_id == 0x12C;
    std::string title_id;
    std::string source_title_name;
    std::string source_content_id;
    authmgr::ApplicationLicenseInfo source_license;
    fs::path host_path;
    if (source_mount) {
        IOState *source_io = process_id == -2 || process_id == -3 ? &io : find_process_io_by_pid(emuenv, process_id);
        if (!source_io)
            return RET_ERROR(SCE_APPMGR_ERROR_PROCESS_NOT_FOUND);
        host_path = vfs::get_app_base_path(emuenv.vita_fs_path, source_io->app_path);
        if (host_path.empty())
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        title_id = source_io->title_id;
        source_content_id = source_io->content_id;
        const SceUID source_info_pid = process_id == -2 || process_id == -3 ? caller_process_id : process_id;
        const auto title_info = find_process_title_info_by_pid(emuenv, source_info_pid);
        if (title_info && title_info->title_id == title_id)
            source_title_name = title_info->title_name;
        else if (source_io == &emuenv.io)
            source_title_name = emuenv.current_app_title;
    }
    if (source_mount && (title_id.empty() || title_id.find_first_of("\\/:") != std::string::npos || title_id == "." || title_id == ".."))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (source_mount && authmgr::resolve_application_license(emuenv.vita_fs_path, title_id, source_content_id, source_license) == authmgr::ApplicationLicenseStatus::Invalid) {
        LOG_ERROR("{}: Cannot resolve application license for Trophy source '{}'", export_name, title_id);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
    }
    const std::string mount_path = source_mount ? "app/" + title_id : "user/" + io.user_id + "/trophy/data/sce_trop";
    if (!source_mount)
        host_path = emuenv.vita_fs_path / "ur0" / fs_utils::utf8_to_path(mount_path);
    std::error_code error;
    if (source_mount) {
        if (!fs::is_directory(host_path, error)) {
            if (error)
                LOG_ERROR("Cannot inspect trophy source directory '{}': {}", host_path, error.message());
            return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
        }
    } else {
        if (io.user_id.empty())
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
        fs::create_directories(host_path, error);
        if (error) {
            LOG_ERROR("Cannot prepare trophy directory '{}': {}", host_path, error.message());
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }
    }
    const std::string mounted_device = source_mount ? "trophy_src0:" : "trophy_sys0:";
    int mount_result = 0;
    if (source_mount) {
        const auto license_root = host_path.parent_path().parent_path() / "license";
        auto app_license_root = license_root / "app";
        error.clear();
        const auto app_license_directory = fs::symlink_status(app_license_root / title_id, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect trophy source license directory for '{}': {}", title_id, error.message());
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }
        if (error || !fs::is_directory(app_license_directory))
            app_license_root = license_root;
        mount_result = vfs::mount_trophy_data(io, host_path, mounted_device, title_id,
            emuenv.vita_fs_path / "ux0" / "patch", app_license_root,
            source_license.file, source_content_id, source_license.key);
    } else {
        mount_result = vfs::mount_trophy_data(io, host_path, mounted_device);
    }
    if (mount_result != 0)
        return RET_ERROR(mount_result);
    io.device_paths.trophy_relative_mount = mounted_device;
    if (source_mount) {
        io.device_paths.trophy_source_process_id = process_id;
        io.device_paths.trophy_source_title_id = title_id;
        io.device_paths.trophy_source_title_name = std::move(source_title_name);
    }
    write_mount_point(mem, mount_point, mounted_device);
    LOG_INFO("{}: TrophyMount mounted {} directory at '{}' for process {} thread {} (source_process {})",
        export_name, source_mount ? "source" : "system", mounted_device, caller_process_id, thread_id, process_id);
    return 0;
}

int appmgr_trophy_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> title_id,
    Ptr<char> mount_point, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: TrophyMountById requested by process {} thread {} mount_id {}",
        export_name, process_id, thread_id, log_hex(mount_id));
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    std::string comm_id;
    if ((mount_id != 0x12F && mount_id != 0x130) || !read_mount_string(mem, title_id, 31, comm_id) || comm_id.empty()
        || comm_id == "." || comm_id == ".." || comm_id.find_first_of("\\/:") != std::string::npos)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    if (io.user_id.empty())
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    const bool title_data_mount = mount_id == 0x12F;
    const std::string mounted_device = title_data_mount ? "trophy_dat0:" : "trophy_dbk0:";
    const std::string title_directory = title_data_mount ? comm_id : comm_id + "_BK";
    const fs::path relative_path = fs::path("user") / fs_utils::utf8_to_path(io.user_id)
        / "trophy" / "data" / fs_utils::utf8_to_path(title_directory);
    const fs::path host_path = emuenv.vita_fs_path / "ur0" / relative_path;
    std::error_code error;
    fs::create_directories(host_path, error);
    if (error) {
        LOG_ERROR("Cannot prepare trophy directory '{}': {}", host_path, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }
    const int mount_result = vfs::mount_trophy_data(io, host_path, mounted_device);
    if (mount_result != 0)
        return RET_ERROR(mount_result);
    io.device_paths.trophy_relative_mount = mounted_device;
    if (title_data_mount)
        io.device_paths.trophy_data_title_id = comm_id;
    write_mount_point(mem, mount_point, mounted_device);
    LOG_INFO("{}: TrophyMountById mounted {} '{}' at '{}' for process {} thread {}",
        export_name, title_data_mount ? "data" : "backup", comm_id, mounted_device, process_id, thread_id);
    return 0;
}

int appmgr_save_data_add_mount(EmuEnvState &emuenv, SceUID thread_id,
    Ptr<const SceAppMgrSaveDataMountParam> param, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    if (!param || !is_valid_addr_len(mem, param.address(), sizeof(SceAppMgrSaveDataMountParam)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);

    SceAppMgrSaveDataMountParam mount_data{};
    if (!read_guest_memory(mem, param.address(), &mount_data, sizeof(mount_data)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    if (std::memcmp(mount_data.mount_point, "savedata1:", sizeof("savedata1:")) != 0)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    for (size_t i = sizeof("savedata1:"); i < sizeof(mount_data.mount_point); ++i) {
        if (mount_data.mount_point[i] != '\0')
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    for (size_t i = 0; i < 4; ++i) {
        if (mount_data.title_id[i] < 'A' || mount_data.title_id[i] > 'Z')
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_TITLE_ID);
    }
    for (size_t i = 4; i < 9; ++i) {
        if (mount_data.title_id[i] < '0' || mount_data.title_id[i] > '9')
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_TITLE_ID);
    }
    for (size_t i = 9; i < sizeof(mount_data.title_id); ++i) {
        if (mount_data.title_id[i] != '\0')
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_TITLE_ID);
    }
    for (const unsigned char ch : mount_data.passcode) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_'))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }

    IOState &io = *context->io;
    if (io.user_id.empty())
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    const fs::path ux0 = emuenv.vita_fs_path / "ux0";
    const fs::path user_root = ux0 / "user";
    const fs::path user_path = user_root / fs_utils::utf8_to_path(io.user_id);
    if (!fs_utils::is_plain_component(ux0) || !fs_utils::is_plain_component(user_root)
        || !fs_utils::is_plain_component(user_path)) {
        LOG_ERROR("{}: unsafe or unavailable savedata user directory for process {}", export_name, process_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    const std::string title_id(mount_data.title_id, 9);
    for (const char *directory_name : { "savedata_vc", "savedata" }) {
        const fs::path savedata_root = user_path / directory_name;
        std::error_code error;
        auto status = fs::symlink_status(savedata_root, error);
        if (error == std::errc::no_such_file_or_directory)
            continue;
        if (error || !fs::is_directory(status) || !fs_utils::is_plain_component(savedata_root)) {
            LOG_ERROR("{}: invalid savedata root '{}'", export_name, savedata_root);
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }

        const fs::path savedata_path = savedata_root / title_id;
        error.clear();
        status = fs::symlink_status(savedata_path, error);
        if (error == std::errc::no_such_file_or_directory)
            continue;
        if (error || !fs::is_directory(status) || !fs_utils::is_plain_component(savedata_path)) {
            LOG_ERROR("{}: invalid savedata directory '{}'", export_name, savedata_path);
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        }

        const int result = vfs::mount_additional_savedata(io, savedata_path);
        if (result == SCE_ERROR_ERRNO_EBUSY)
            return RET_ERROR(SCE_APPMGR_ERROR_ALREADY_MOUNTED);
        if (result != 0)
            return RET_ERROR(result);

        const auto reject_mount = [&](int error) {
            const int unmount_result = vfs::unmount_additional_savedata(io);
            if (unmount_result != 0) {
                LOG_ERROR("{}: failed to roll back savedata1: after Keystone verification error {}: {}",
                    export_name, error, unmount_result);
                return unmount_result;
            }
            return error;
        };
        vfs::FileBuffer keystone_buffer;
        int keystone_open_error = 0;
        if (!read_file_to_buffer(io, "savedata1:/sce_sys/keystone", emuenv.vita_fs_path, keystone_buffer,
                export_name, 0x60, &keystone_open_error))
            return RET_ERROR(reject_mount(keystone_open_error < 0 ? keystone_open_error : SCE_ERROR_ERRNO_EIO));
        if (keystone_buffer.size() != 0x60)
            return RET_ERROR(reject_mount(SCE_APPMGR_ERROR_PASSCODE_MISMATCH));

        std::array<SceUInt8, 0x60> keystone{};
        std::array<SceUInt8, 0x20> passcode{};
        std::copy(keystone_buffer.begin(), keystone_buffer.end(), keystone.begin());
        std::copy_n(mount_data.passcode, passcode.size(), passcode.begin());
        const GuestStackAlloc verifier_args(*context->thread->cpu, keystone.size() + passcode.size());
        const Address passcode_address = verifier_args.address() + keystone.size();
        if (!write_guest_memory(mem, verifier_args.address(), keystone.data(), keystone.size())
            || !write_guest_memory(mem, passcode_address, passcode.data(), passcode.size()))
            return RET_ERROR(reject_mount(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS));

        const int verification_result = CALL_EXPORT(SceSblPostSsMgrForDriver_F86F1452,
            Ptr<const SceUInt8>(verifier_args.address()), Ptr<const SceUInt8>(passcode_address));
        if (verification_result != SCE_KERNEL_OK) {
            LOG_WARN("{}: Keystone passcode verification failed for '{}'", export_name, title_id);
            return RET_ERROR(reject_mount(SCE_APPMGR_ERROR_PASSCODE_MISMATCH));
        }

        LOG_INFO("{}: mounted and authenticated savedata for '{}' for process {} thread {}",
            export_name, title_id, process_id, thread_id);
        return 0;
    }

    LOG_WARN("{}: no savedata directory found for title '{}'", export_name, title_id);
    return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
}

int appmgr_umount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> mount_point_ptr, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: AppMgrUmount requested by process {} thread {}", export_name, process_id, thread_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    std::string mount_point;
    if (!read_mount_string(mem, mount_point_ptr, 15, mount_point)) {
        LOG_ERROR("{}: AppMgrUmount invalid mount-point pointer {} from process {} thread {}",
            export_name, log_hex(mount_point_ptr.address()), process_id, thread_id);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    const auto log_unmounted = [&](const char *kind) {
        LOG_INFO("{}: AppMgrUmount removed {} mount '{}' for process {} thread {}",
            export_name, kind, mount_point, process_id, thread_id);
    };
    LOG_INFO("{}: AppMgrUmount mount '{}' requested by process {} thread {}", export_name, mount_point, process_id, thread_id);
    if (mount_point == "savedata1:") {
        const int result = vfs::unmount_additional_savedata(io);
        if (result != 0)
            return RET_ERROR(result);
        log_unmounted("savedata");
        return 0;
    }
    if (vfs::unmount_game_data(io, mount_point)) {
        log_unmounted("game-data");
        return 0;
    }
    if (vfs::unmount_appmeta(io, mount_point)) {
        log_unmounted("appmeta");
        return 0;
    }
    if (vfs::unmount_app_data(io, mount_point)) {
        log_unmounted("app-data");
        return 0;
    }
    if (vfs::unmount_theme_data(io, mount_point)) {
        log_unmounted("theme-data");
        return 0;
    }
    if (vfs::unmount_trophy_data(io, mount_point)) {
        if (io.device_paths.trophy_relative_mount == mount_point)
            io.device_paths.trophy_relative_mount.clear();
        log_unmounted("trophy-data");
        return 0;
    }
    if (mount_point == "ux0:picture" || mount_point == "friend0:" || mount_point == "psnmsg0:"
        || mount_point == "near0:" || mount_point == "ux0:music" || mount_point == "ux0:calendar"
        || mount_point == "ux0:video" || mount_point == "sqlite0:/" || mount_point == "attach0:/"
        || mount_point == "ux0:pspemu/" || mount_point == "checkout0:/" || mount_point == "webbrowser0:/"
        || mount_point == "ux0:mms/photo" || mount_point == "ux0:mms/music" || mount_point == "ux0:mms/video") {
        LOG_INFO("{}: AppMgrUmount accepted fixed legacy alias '{}' (no VFS mount to remove) for process {} thread {}",
            export_name, mount_point, process_id, thread_id);
        return 0;
    }
    LOG_WARN("{}: AppMgrUmount could not find mount '{}' for process {} thread {}", export_name, mount_point, process_id, thread_id);
    return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
}

int appmgr_work_dir_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<char> mount_point,
    bool is_system_program, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: WorkDirMount requested by process {} thread {} mount_id {} output {}", export_name, process_id,
        thread_id, log_hex(mount_id), log_hex(mount_point.address()));
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context) {
        LOG_ERROR("{}: WorkDirMount cannot resolve caller IO context: {}", export_name, log_hex(context.error()));
        return RET_ERROR(context.error());
    }
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!valid_mount_output(mem, mount_point)) {
        LOG_ERROR("{}: WorkDirMount received an invalid output pointer {}", export_name, log_hex(mount_point.address()));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    if (mount_id == 0xCA && !is_system_program) {
        LOG_WARN("{}: WorkDirMount denied mount_id {} for a non-system program", export_name, log_hex(mount_id));
        return RET_ERROR(SCE_APPMGR_ERROR_PERMISSION);
    }

    const char *source_path = nullptr;
    switch (mount_id) {
    case 0xC8: source_path = "ur0:temp/sqlite"; break;
    case 0xC9: source_path = "ur0:temp/attach"; break;
    case 0xCA: source_path = "ux0:pspemu"; break;
    case 0xCC: source_path = "ur0:temp/checkout"; break;
    case 0xCE: source_path = "ur0:temp/webbrowser"; break;
    default:
        LOG_WARN("{}: WorkDirMount rejected unsupported mount_id {}", export_name, log_hex(mount_id));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }

    const fs::path directory = expand_path(io, source_path, emuenv.vita_fs_path);
    if (directory.empty()) {
        LOG_ERROR("{}: WorkDirMount could not resolve source path '{}'", export_name, source_path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        LOG_ERROR("{}: Cannot prepare work directory '{}': {}", export_name, source_path, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }

    const auto canonical_source = fs::canonical(directory, error);
    if (error) {
        LOG_ERROR("{}: Cannot canonicalize work directory '{}': {}", export_name, source_path, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }

    std::string mounted_path;
    {
        std::lock_guard lock(io.appmeta_mutex);
        for (const auto &[key, pfs_name] : io.virtual_pfs_mounts) {
            if (key.type != vfs::MountType::AppData)
                continue;
            const auto existing = io.mounts.get_directory(pfs_name);
            if (!existing || existing->canonical_source != canonical_source)
                continue;
            if (key.id.size() >= 16) {
                LOG_ERROR("{}: WorkDirMount alias '{}' is too large for the output buffer (process {} thread {})",
                    export_name, key.id, process_id, thread_id);
                return RET_ERROR(SCE_APPMGR_ERROR_BUFFER_TOO_SMALL);
            }
            write_mount_point(mem, mount_point, key.id);
            LOG_INFO("{}: WorkDirMount found existing alias '{}' for process {} thread {}; returning ALREADY_MOUNTED",
                export_name, key.id, process_id, thread_id);
            return RET_ERROR(SCE_APPMGR_ERROR_ALREADY_MOUNTED);
        }
        if (const int result = vfs::mount_app_data_alias_locked(io, directory, io.title_id, mounted_path); result != 0) {
            LOG_ERROR("{}: WorkDirMount failed to mount '{}' for process {} thread {} (result {})", export_name,
                directory.string(), process_id, thread_id, log_hex(result));
            return RET_ERROR(result);
        }
    }
    if (mounted_path.size() >= 16) {
        LOG_INFO("{}: WorkDirMount rollback unmount '{}' for process {} thread {}", export_name, mounted_path, process_id, thread_id);
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("{}: Cannot roll back oversized work directory mount '{}' for process {} thread {}", export_name,
                mounted_path, process_id, thread_id);
        LOG_ERROR("{}: WorkDirMount alias '{}' is too large for the output buffer (process {} thread {})", export_name,
            mounted_path, process_id, thread_id);
        return RET_ERROR(SCE_APPMGR_ERROR_BUFFER_TOO_SMALL);
    }
    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("{}: WorkDirMount mounted type {} at '{}' for process {} thread {}", export_name, log_hex(mount_id),
        mounted_path, process_id, thread_id);
    return 0;
}

int appmgr_work_dir_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> id,
    Ptr<char> mount_point, const char *export_name) {
    const SceUID process_id = get_appmgr_caller_process_id(emuenv, thread_id);
    LOG_INFO("{}: WorkDirMountById requested by process {} thread {} mount_id {}", export_name, process_id,
        thread_id, log_hex(mount_id));
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (mount_id != 205 && mount_id != 207)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    std::string id_string;
    if (!read_mount_string(mem, id, 9, id_string) || !valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto valid_title_id = [](std::string_view value) {
        return value.size() == 9
            && std::ranges::all_of(value.begin(), value.begin() + 4, [](unsigned char ch) { return ch >= 'A' && ch <= 'Z'; })
            && std::ranges::all_of(value.begin() + 4, value.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
    };
    if (!valid_title_id(id_string) || !valid_title_id(io.title_id))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const std::string source_path = mount_id == 205
        ? "ux0:cache/" + io.title_id
        : "ux0:temp/app_work/" + id_string + "/rec";
    const fs::path directory = expand_path(io, source_path.c_str(), emuenv.vita_fs_path);
    if (directory.empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        LOG_ERROR("Cannot prepare work directory '{}': {}", source_path, error.message());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }
    std::string mounted_path;
    const int result = vfs::mount_app_data(io, directory, io.title_id, {}, mounted_path);
    if (result != 0) {
        LOG_ERROR("{}: WorkDirMountById failed to mount '{}' for process {} thread {} (result {})", export_name,
            directory.string(), process_id, thread_id, log_hex(result));
        return RET_ERROR(result);
    }
    if (mounted_path.size() >= 16) {
        LOG_INFO("{}: WorkDirMountById rollback unmount '{}' for process {} thread {}", export_name, mounted_path,
            process_id, thread_id);
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("{}: Cannot roll back oversized work directory mount '{}' for process {} thread {}", export_name,
                mounted_path, process_id, thread_id);
        return RET_ERROR(SCE_APPMGR_ERROR_BUFFER_TOO_SMALL);
    }
    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("{}: WorkDirMountById mounted type {} for '{}' at '{}' for process {} thread {}", export_name,
        log_hex(mount_id), id_string, mounted_path, process_id, thread_id);
    return 0;
}

SceInt32 appmgr_safe_memory(EmuEnvState &emuenv, SceUID thread_id, void *buffer, SceSize size, SceOff offset,
    const char *export_name, bool save) {
    if (!buffer)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto context = get_process_io_context(emuenv, thread_id, save ? "SaveSafeMemory" : "LoadSafeMemory");
    if (!context)
        return RET_ERROR(context.error());
    const auto limit = context->io->safe_memory_size;
    if (!safe_memory::valid_range(offset, size, limit)) {
        LOG_ERROR("{}: safe memory range offset={}, size={}, limit={}, thread={}", export_name, offset, size,
            limit, thread_id);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    }
    const auto result = execute_savedata_safe_memory(emuenv, *context->io, buffer, size, offset, export_name, save);
    if (result < 0)
        return RET_ERROR(result);
    return save || result > 0 ? static_cast<SceInt32>(size) : 0;
}

int appmgr_get_app_state(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrAppState> app_state, SceUInt32 size,
    SceUInt32 build_version, const char *export_name) {
    constexpr SceUInt32 max_build_version = 0x03650011;
    const bool bad_args = size != sizeof(SceAppMgrAppState) || build_version > max_build_version;
    if (!bad_args && !app_state)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceAppMgrAppState state{};
    if (!bad_args) {
        const auto *events = get_process_appmgr_events(emuenv, thread_id);
        if (!events)
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
        state.appEventNum = events->pending_count();
    }
    if (app_state && !copy_to_guest(thread->cpu->mem, app_state.address(), &state, sizeof(state)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (bad_args)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    return 0;
}

int appmgr_relaunch_secondary_process(EmuEnvState &emuenv, SceUID thread_id,
    SecondaryProcessLoadExec load_exec, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::string self_path = load_exec.app_path + "/" + load_exec.relative_self_path;
    if (self_path.size() > 291)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);

    auto path_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(self_path.size() + 1), "AppMgr_LoadExec_path");
    auto title_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(load_exec.title_id.size() + 1), "AppMgr_LoadExec_title");
    if (!path_buffer || !title_buffer)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    if (!write_guest_memory(thread->cpu->mem, path_buffer.get(), self_path.c_str(), static_cast<uint32_t>(self_path.size() + 1))
        || !write_guest_memory(thread->cpu->mem, title_buffer.get(), load_exec.title_id.c_str(), static_cast<uint32_t>(load_exec.title_id.size() + 1))) {
        LOG_ERROR("{} could not stage LoadExec replacement path for app {}", export_name, log_hex(load_exec.app_id));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    const int launch_result = appmgr_launch_app_by_path(emuenv, thread_id,
        path_buffer.get_ptr<const char>(), title_buffer.get_ptr<const char>(), 0, {}, load_exec.process_attr, {},
        export_name, load_exec.launch_mode, false, false, &load_exec, false, false);
    if (launch_result < 0)
        return RET_ERROR(launch_result);

    const int start_result = load_exec.activated && !(load_exec.process_attr & 1)
        ? appmgr_activate_app(emuenv, load_exec.app_id)
        : appmgr_start_background_app(emuenv, thread_id, load_exec.app_id, false, export_name);
    if (start_result < 0) {
        LOG_ERROR("{} could not start LoadExec replacement app {}: {}", export_name,
            log_hex(load_exec.app_id), log_hex(start_result));
        if (load_exec.activated && !(load_exec.process_attr & 1)) {
            const int cleanup_result = appmgr_destroy_app_by_app_id(emuenv, thread_id, load_exec.app_id,
                false, export_name, 5);
            if (cleanup_result < 0)
                LOG_ERROR("{} could not clean up failed LoadExec replacement app {}: {}", export_name,
                    log_hex(load_exec.app_id), log_hex(cleanup_result));
        }
        return RET_ERROR(start_result);
    }
    return 0;
}

int appmgr_get_app_mgr_state(EmuEnvState &emuenv, SceUID thread_id, Ptr<void> state, bool is_system_program,
    const char *export_name) {
    if (!state)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    if (!is_system_program)
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    std::array<SceUInt32, 32> state_values{};
    {
        const std::lock_guard lock(processes->mutex);
        state_values = processes->app_mgr_state;
    }
    if (!write_guest_memory(caller->cpu->mem, state.address(), state_values.data(), sizeof(state_values)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    return 0;
}

std::expected<SceUID, SceInt32> appmgr_get_budget_info_id(EmuEnvState &emuenv, SceUID thread_id,
    Ptr<SceKernelBudgetInfo> info, bool is_system_program) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID));
    if (!info)
        return std::unexpected(static_cast<SceInt32>(SCE_APPMGR_ERROR_NULL_POINTER));
    const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
    if (!identity)
        return std::unexpected(static_cast<SceInt32>(SCE_KERNEL_ERROR_ERROR));
    if (!identity->is_shell() && !is_system_program)
        return std::unexpected(static_cast<SceInt32>(SCE_APPMGR_ERROR_PERMISSION));
    if (identity->is_system_budget())
        return SCE_KERNEL_SHELL_BUDGET_ALIAS;
    if (!identity->is_mini_budget())
        return std::unexpected(static_cast<SceInt32>(SCE_APPMGR_ERROR_SHELL_ONLY));
    return identity->budget_id;
}

int appmgr_get_current_bgm_state(EmuEnvState &emuenv, SceUID thread_id, AppMgrBgmState *state,
    const char *export_name) {
    if (!state)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto bgm_state = get_appmgr_bgm_state(emuenv, *pid);
    if (!bgm_state) {
        LOG_ERROR("{}: BGM state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    *state = *bgm_state;
    return 0;
}

int appmgr_get_running_app_id_list_from_arguments(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceInt32> app_ids,
    SceUInt32 count, Ptr<const SceUInt32> arguments) {
    constexpr const char *export_name = "GetRunningAppIdListForShell";
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = thread->cpu->mem;
    const GuestMemoryRange range{ arguments.address(), 2 * sizeof(SceUInt32) };
    const uint64_t pin = arguments ? pin_guest_memory(mem, std::span(&range, 1)) : 0;
    if (!pin) {
        LOG_ERROR("Invalid running application list syscall arguments {}", log_hex(arguments.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    SceUInt32 size = 0;
    for (size_t i = 0; i < sizeof(size); ++i)
        size |= static_cast<SceUInt32>(*Ptr<const uint8_t>(arguments.address() + static_cast<Address>(i)).get(mem)) << (i * 8);
    unpin_guest_memory(mem, pin);
    if (count > 20 || size != count * sizeof(SceInt32)) {
        LOG_ERROR("Invalid running application list syscall size {} for capacity {}", size, count);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    }
    return appmgr_get_running_app_id_list(emuenv, thread_id, app_ids, count);
}

int appmgr_destroy_app_by_name(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> name,
    bool is_system_program, const char *export_name) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_shell_caller(emuenv, thread_id) && !is_system_program)
        return RET_ERROR(SCE_APPMGR_ERROR_PERMISSION);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    std::string app_name;
    if (name && !read_mount_string(caller->cpu->mem, name, 32, app_name))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const bool destroy_caller = app_name.empty();
    SceUID app_id = 0;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(), [&](const auto &process) {
            return process->app_id && (destroy_caller ? process->pid == *caller_pid : process->title_id == app_name);
        });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        if ((*it)->state == SecondaryProcess::State::starting)
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        app_id = (*it)->app_id;
        if (std::ranges::find(processes->pending_destroy_app_ids, app_id) != processes->pending_destroy_app_ids.end())
            return 0;
        if (processes->shell_events.size() + processes->reserved_shell_events >= 179)
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        try {
            processes->pending_destroy_app_ids.push_back(app_id);
            try {
                SceAppMgrShellEvent event{};
                event.event = 18;
                appmgr_queue_shell_event(*processes, event);
            } catch (const std::bad_alloc &) {
                processes->pending_destroy_app_ids.pop_back();
                throw;
            }
        } catch (const std::bad_alloc &) {
            LOG_ERROR("{} could not queue destruction of app {}", export_name, log_hex(app_id));
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
    }
    if (destroy_caller)
        caller->exit(0);
    return 0;
}

int appmgr_set_power_save_mode(EmuEnvState &emuenv, SceInt32 mode, SceInt32 suspend_background_apps) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard lock(processes->mutex);
    processes->power_save_mode = mode;
    processes->power_save_suspend_background_apps = suspend_background_apps;
    LOG_DEBUG("Set AppMgr power-save mode to {} (suspend background apps: {})", mode, suspend_background_apps);
    return 0;
}

int appmgr_set_bgm_proxy_app(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_name,
    int is_system_program, const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!thread || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (is_system_program != 1) {
        LOG_WARN("{}: process {} cannot set a BGM proxy (IsSystemProgram returned {})", export_name, *pid, is_system_program);
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    std::array<char, 32> proxy_name{};
    MemState &mem = thread->cpu->mem;
    if (app_name) {
        for (size_t i = 0; i < proxy_name.size(); ++i) {
            if (i > std::numeric_limits<Address>::max() - app_name.address())
                return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
            const Ptr<const char> current(app_name.address() + static_cast<Address>(i));
            if (!current.valid(mem))
                return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
            proxy_name[i] = *current.get(mem);
            if (!proxy_name[i])
                break;
        }
    }
    const auto proxy_name_end = std::find(proxy_name.begin(), proxy_name.end(), '\0');
    const std::string_view proxy_name_view(proxy_name.data(), static_cast<size_t>(proxy_name_end - proxy_name.begin()));
    const std::lock_guard lock(processes->mutex);
    for (const auto &process : processes->processes) {
        if (process->pid != *pid)
            continue;
        std::copy(proxy_name.begin(), proxy_name.end(), process->launch_status.bgm_proxy_app_name);
        LOG_INFO("{}: process {} set BGM proxy app '{}'", export_name, *pid, proxy_name_view);
        return 0;
    }
    LOG_ERROR("{}: cannot set BGM proxy for untracked process {}", export_name, *pid);
    return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
}

int appmgr_set_shell_screen_orientation(EmuEnvState &emuenv, SceUID thread_id, int orientation,
    bool is_system_program, const char *export_name) {
    if (orientation < 1 || orientation > 4)
        return RET_ERROR(SCE_APPMGR_ERROR_PARAM);
    if (!is_system_program)
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto primary = emuenv.kernel.get_process_identity(emuenv.mem);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    SceAppMgrShellEvent orientation_event{};
    orientation_event.event = 17;
    try {
        const std::lock_guard lock(processes->mutex);
        if (emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
            processes->primary_system_orientation = orientation;
        } else {
            const auto process = std::find_if(processes->processes.begin(), processes->processes.end(),
                [pid](const auto &candidate) { return candidate->pid == *pid; });
            if (process == processes->processes.end())
                return RET_ERROR(SCE_APPMGR_ERROR_SHELL_ONLY);
            (*process)->launch_status.system_orientation = orientation;
        }
        if (primary && primary->is_shell())
            appmgr_queue_shell_event(*processes, orientation_event);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot queue Shell orientation status update", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    return 0;
}

int appmgr_acquire_bgm_port_with_priority(EmuEnvState &emuenv, SceUID thread_id, int priority,
    const char *export_name) {
    LOG_INFO("{}: BGM port acquisition requested by thread {} with priority {}", export_name, thread_id, priority);
    if (priority < 0)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
    if (!bgm) {
        LOG_ERROR("{}: BGM state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    try {
        if (!bgm->acquire(*pid, priority)) {
            LOG_WARN("{}: BGM port is busy for process {} at priority {}", export_name, *pid, priority);
            return RET_ERROR(SCE_APPMGR_ERROR_BGM_PORT_BUSY);
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate BGM state for process {}", export_name, *pid);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    LOG_INFO("{}: process {} acquired BGM port with priority {}", export_name, *pid, priority);
    return 0;
}

int appmgr_destroy_other_app_by_pid(EmuEnvState &emuenv, SceUID thread_id, SceUID process_id,
    const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    SceInt32 app_id = 0;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [process_id](const auto &process) { return process->pid == process_id && process->app_id != 0; });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        app_id = (*it)->app_id;
    }
    const int result = appmgr_destroy_other_apps(emuenv, thread_id, app_id, export_name);
    return result < 0 ? RET_ERROR(result) : result;
}

int appmgr_get_app_id_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id) {
    constexpr const char *export_name = "GetAppIdByAppId";
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    if (app_id == -2) {
        const auto caller = emuenv.kernel.get_thread(thread_id);
        if (!caller)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        if (const auto app = find_secondary_app_by_pid(emuenv, *pid))
            return app->status.app_id;
        return emuenv.kernel.is_primary_address_space(caller->cpu->mem) ? 0 : -1;
    }
    if (app_id == -3) {
        if (const auto app = find_game_budget_secondary_app(emuenv))
            return app->status.app_id;
        return -1;
    }
    if (app_id == -4) {
        if (const auto app = find_active_secondary_app(emuenv))
            return app->status.app_id;
        return -1;
    }
    if (app_id >= 0) {
        const auto caller = emuenv.kernel.get_thread(thread_id);
        if (!caller)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        if (app_id == 0 && emuenv.kernel.is_primary_address_space(caller->cpu->mem))
            return 0;
        if (const auto app = find_secondary_app_by_id(emuenv, app_id, true))
            return app->status.app_id;
    }
    return -1;
}

int appmgr_get_process_id_by_app_id_for_shell(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    const char *export_name) {
    LOG_DEBUG_ONCE("{} called for app ID {}", export_name, app_id);
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    if (app_id == -2) {
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        return pid ? *pid : RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    if (app_id == -1) {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        if (emuenv.display.active_display_pid > 0)
            return emuenv.display.active_display_pid;
        LOG_TRACE("{} found no active display process for app ID -1", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
    }
    if (app_id == -4) {
        auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
        if (!processes) {
            LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        const std::lock_guard lock(processes->mutex);
        const auto active = std::ranges::find_if(processes->processes, [](const auto &process) {
            return process->activated && process->state == SecondaryProcess::State::started;
        });
        if (active == processes->processes.end()) {
            LOG_TRACE("{} found no pending or active process for app ID -4", export_name);
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        }
        return (*active)->pid;
    }
    if (app_id < -1) {
        LOG_ERROR("{}: special app ID {} is not implemented", export_name, app_id);
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    if (const auto app = find_secondary_app_by_id(emuenv, app_id))
        return app->status.process_id;
    if (const auto unloaded_app = find_unloaded_app_by_id(emuenv, app_id)) {
        LOG_TRACE("{} returned process {} for recently unloaded app ID {}", export_name, unloaded_app->status.process_id, app_id);
        return unloaded_app->status.process_id;
    }
    LOG_ERROR("{} could not find process for app ID {}", export_name, app_id);
    return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
}

int appmgr_release_bgm_port(EmuEnvState &emuenv, SceUID thread_id, const char *export_name) {
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
    if (!bgm) {
        LOG_ERROR("{}: BGM state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    bgm->release(*pid);
    LOG_INFO("{}: process {} released its BGM port", export_name, *pid);
    return 0;
}

int appmgr_restore_bgm_setting(EmuEnvState &emuenv, SceUID thread_id, const char *export_name) {
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
    if (!bgm) {
        LOG_ERROR("{}: BGM state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    try {
        if (!bgm->restore(*pid))
            return RET_ERROR(SCE_APPMGR_ERROR_BGM_PORT_BUSY);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate BGM state for process {}", export_name, *pid);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    return 0;
}

int appmgr_restore_display_setting(EmuEnvState &emuenv, SceUID thread_id) {
    constexpr const char *export_name = "RestoreDisplaySettingForShell";
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    SceUID back_render_pid = 0;
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        back_render_pid = emuenv.display.active_display_pid;
    }
    if (back_render_pid > 0)
        display::select_process_frame(emuenv.display, back_render_pid);
    emuenv.renderer->should_display = true;
    return 0;
}

int appmgr_set_bgm_sub_priority(EmuEnvState &emuenv, SceUID thread_id, int enabled, int priority,
    const char *export_name) {
    if (priority < 0)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!pid)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    auto *bgm = emuenv.kernel.obj_store.get<AppMgrBgm>();
    if (!bgm) {
        LOG_ERROR("{}: BGM state is not initialized", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    try {
        bgm->set_sub_priority(*pid, enabled != 0, priority);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate BGM state for process {}", export_name, *pid);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    LOG_INFO("{}: process {} set BGM sub-priority enabled={} priority={}", export_name, *pid, enabled != 0, priority);
    return 0;
}

bool appmgr_update_display_merge_conf(EmuEnvState &emuenv, SceUInt32 setting, SceUInt32 alpha) {
    const std::lock_guard lock(emuenv.display.display_info_mutex);
    auto &config = emuenv.display.appmgr_merge_config;
    if (config.setting == setting && config.alpha == alpha)
        return false;
    config.setting = setting;
    config.alpha = alpha;
    return true;
}

int appmgr_set_infobar_state(EmuEnvState &emuenv, SceUID thread_id, int visibility, int color, int transparency) {
    constexpr const char *export_name = "SetInfobarState";
    if (visibility < 0 || visibility > 1 || color < 0 || color > 1 || transparency < 0 || transparency > 1)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const AppMgrInfobarState state{ static_cast<SceUInt8>(visibility), static_cast<SceUInt8>(color),
        static_cast<SceUInt8>(transparency), 0 };
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        emuenv.appmgr_infobar_visibility.store(visibility, std::memory_order_relaxed);
        emuenv.appmgr_infobar_color.store(color, std::memory_order_relaxed);
        emuenv.appmgr_infobar_transparency.store(transparency, std::memory_order_relaxed);
        return 0;
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("SetInfobarState: AppMgr process state is not initialized");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const std::lock_guard lock(processes->mutex);
    const auto process = std::find_if(processes->processes.begin(), processes->processes.end(),
        [pid](const auto &candidate) { return candidate->pid == *pid && candidate->app_id; });
    if (process == processes->processes.end())
        return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
    (*process)->launch_status.infobar = state;
    return 0;
}

int appmgr_get_system_data_file(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 location,
    Ptr<uint8_t> buffer, SceSize size, const char *export_name) {
    LOG_INFO("{} location={} buffer={} size={}", export_name, location, log_hex(buffer.address()), size);
    if (location != 0) {
        if (location == 3 || location == 4) {
            LOG_WARN("{}: system-data location {} is not implemented", export_name, location);
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }
        LOG_ERROR("{}: invalid system-data location {}", export_name, location);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    }
    if (!buffer || size > 0x8000)
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    IOState &io = *context->io;
    MemState &mem = context->thread->cpu->mem;
    const std::string path = "ur0:user/" + io.user_id + "/np/myprofile.dat";
    SceIoStat stat{};
    const int stat_result = stat_file(io, path.c_str(), &stat, emuenv.vita_fs_path, export_name);
    if (stat_result < 0)
        return stat_result;
    if (stat.st_size < 1)
        return static_cast<int>(SCE_APPMGR_ERROR_SYSTEM_DATA_READ);
    if (static_cast<int64_t>(size) < stat.st_size)
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    const SceSize data_size = static_cast<SceSize>(stat.st_size);
    const SceUID fd = open_file(io, path.c_str(), SCE_O_RDONLY, 0, emuenv.vita_fs_path, export_name);
    if (fd < 0)
        return fd;
    const GuestMemoryRange destination_range{ buffer.address(), data_size };
    const uint64_t destination_pin = pin_guest_memory(mem, std::span(&destination_range, 1));
    if (!destination_pin) {
        const int close_result = close_file(io, fd, export_name);
        if (close_result < 0)
            LOG_WARN("{}: failed to close profile file after invalid buffer (error {})", export_name, close_result);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    std::vector<uint8_t> data(data_size);
    const int read_size = read_file(data.data(), io, fd, data_size, export_name);
    const int close_result = close_file(io, fd, export_name);
    if (close_result < 0)
        LOG_WARN("{}: failed to close profile file (error {})", export_name, close_result);
    if (read_size != static_cast<int>(data_size)) {
        std::memset(buffer.get(mem), 0, data_size);
        unpin_guest_memory(mem, destination_pin);
        LOG_ERROR("{}: failed to read profile file (read {} of {} bytes)", export_name, read_size, data_size);
        return static_cast<int>(SCE_APPMGR_ERROR_SYSTEM_DATA_READ);
    }
    std::memcpy(buffer.get(mem), data.data(), data_size);
    unpin_guest_memory(mem, destination_pin);
    LOG_INFO("{}: returned {} profile bytes", export_name, read_size);
    return read_size;
}

int appmgr_is_pid_shell_and_crashed(EmuEnvState &emuenv, SceUID thread_id, SceUID pid,
    const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto shell = emuenv.kernel.get_process_identity(emuenv.mem);
    const bool shell_matches = shell && shell->is_shell() && shell->pid == pid;
    bool shell_running = false;
    if (shell_matches) {
        const std::lock_guard lock(emuenv.kernel.mutex);
        for (const auto &[_, candidate] : emuenv.kernel.threads) {
            if (&candidate->cpu->mem == &emuenv.mem) {
                shell_running = true;
                break;
            }
        }
    }
    const int shell_run_status = shell_running ? 16 : 0;
    const int crashed = shell_matches && shell_run_status != 16;
    LOG_DEBUG_ONCE("{}: pid {} shell pid {} run status {} crashed {}", export_name, pid,
        shell ? shell->pid : 0, shell_run_status, crashed);
    return crashed;
}

int appmgr_launch_app_by_name_2nd_stage(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    Ptr<const char> path, SceUInt32 budget_size, SceUInt32 process_attr, Ptr<const void> option, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    const MemState &mem = thread->cpu->mem;
    LOG_INFO("{} arguments: app_id={}, thread_id={}, path='{}', budget_size={}, process_attr={}, option={}",
        export_name, log_hex(app_id), thread_id, appmgr_mount_log_string(mem, path, 291), budget_size,
        log_hex(process_attr), log_hex(option.address()));

    std::string self_path;
    if (!read_mount_string(thread->cpu->mem, path, 291, self_path)) {
        LOG_ERROR("LaunchAppByName2ndStage received an invalid path");
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    if (process_attr & ~APPMGR_PROCESS_ATTR_MASK) {
        LOG_ERROR("LaunchAppByName2ndStage received unsupported process attributes {}", log_hex(process_attr));
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID);
    }
    std::optional<AppMgrLaunchOption> launch_option;
    if (option) {
        launch_option = read_appmgr_launch_option(thread->cpu->mem, option);
        if (!launch_option) {
            LOG_ERROR("LaunchAppByName2ndStage received an invalid option block at {}", log_hex(option.address()));
            return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (!appmgr_launch_option_supported(*launch_option, true)) {
            LOG_ERROR("LaunchAppByName2ndStage requested unsupported non-default options");
            return static_cast<int>(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }
    }
    const AppMgrLaunchRequest launch_request = make_appmgr_launch_request(self_path, budget_size, process_attr,
        launch_option ? &*launch_option : nullptr);
    const AppMgrBudgetType budget_type = launch_request.budget_type.value_or(AppMgrBudgetType::mini);
    if (launch_request.physical_contiguous_size)
        LOG_WARN("LaunchAppByName2ndStage ignores requested physical contiguous memory {} for '{}' because it is not emulated",
            log_hex(launch_request.physical_contiguous_size), self_path);
    if (launch_request.use_common_dialog)
        LOG_WARN("LaunchAppByName2ndStage cannot reserve Common Dialog budget memory for '{}' because process budgets are not emulated", self_path);

    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot complete a Shell launch without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    if (const auto pending_launch = find_pending_shell_launch_by_id(emuenv, app_id)) {
        const auto eboot_separator = self_path.rfind('/');
        const auto title_separator = eboot_separator == std::string::npos || eboot_separator == 0
            ? std::string::npos
            : self_path.rfind('/', eboot_separator - 1);
        if (eboot_separator == std::string::npos || title_separator == std::string::npos
            || self_path.substr(eboot_separator + 1) != "eboot.bin") {
            LOG_ERROR("LaunchAppByName2ndStage cannot derive a title ID from target path '{}'", self_path);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
        }
        std::string title_id = self_path.substr(title_separator + 1, eboot_separator - title_separator - 1);
        if (title_id.empty() || title_id.size() > 31
            || !std::ranges::all_of(title_id, [](unsigned char ch) {
                   return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
               })) {
            LOG_ERROR("LaunchAppByName2ndStage received invalid target title ID '{}'", title_id);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
        }
        if (pending_launch->kind == PendingShellLaunch::Kind::app_name && title_id != pending_launch->target) {
            if (pending_launch->target == "NPXS10016" && title_id == "NPXS10015") {
                title_id = pending_launch->target;
            } else {
                LOG_ERROR("LaunchAppByName2ndStage resolved '{}' for pending application '{}'",
                    title_id, pending_launch->target);
                return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
            }
        }

        auto title_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(title_id.size() + 1), "AppMgr_pending_title_id");
        auto param_buffer = alloc_block(thread->cpu->mem,
            static_cast<uint32_t>(pending_launch->launch_param.size() + 1), "AppMgr_pending_launch_param");
        if (!title_buffer || !param_buffer)
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        if (!write_guest_memory(thread->cpu->mem, title_buffer.get(), title_id.c_str(), static_cast<uint32_t>(title_id.size() + 1))
            || (pending_launch->has_launch_param
                && !write_guest_memory(thread->cpu->mem, param_buffer.get(), pending_launch->launch_param.c_str(),
                    static_cast<uint32_t>(pending_launch->launch_param.size() + 1))))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const Ptr<const char> launch_param = pending_launch->has_launch_param
            ? param_buffer.get_ptr<const char>()
            : Ptr<const char>{};

        bool already_loaded = false;
        {
            const std::lock_guard lock(processes->mutex);
            already_loaded = std::ranges::any_of(processes->processes, [&title_id](const auto &process) {
                return process->title_id == title_id;
            });
        }
        SecondaryProcessLoadExec pending_load{};
        pending_load.app_id = pending_launch->app_id;
        pending_load.initial_app_id = pending_launch->app_id;
        pending_load.ux0_app = appmgr_is_basic_app_launch(self_path, "ux0", title_id);
        pending_load.pd0_app = appmgr_is_basic_app_launch(self_path, "pd0", title_id);
        pending_load.firmware_app = self_path.starts_with("vs0:") || pending_load.pd0_app;
        pending_load.redirect_stdio = emuenv.io.redirect_stdio;
        pending_load.user_id = emuenv.io.user_id;
        pending_load.process_attr = process_attr;
        pending_load.launch_mode = pending_launch->status.launch_mode;
        pending_load.app_path = self_path.substr(0, eboot_separator);
        pending_load.relative_self_path = self_path.substr(eboot_separator + 1);
        pending_load.title_id = title_id;
        pending_load.user_name = emuenv.io.user_name;
        pending_load.launch_param = pending_launch->launch_param;
        if (pending_launch->has_launch_param)
            pending_load.arguments.push_back(pending_launch->launch_param);
        pending_load.launch_status = pending_launch->status;
        std::copy_n(title_id.begin(), std::min(title_id.size(), sizeof(pending_load.launch_status.app_name)),
            pending_load.launch_status.app_name);
        const int materialize_result = appmgr_launch_app_by_path(emuenv, thread_id, path,
            title_buffer.get_ptr<const char>(), budget_size, launch_param, process_attr,
            option, "LaunchAppByName2ndStage", pending_launch->status.launch_mode, false, true,
            already_loaded ? nullptr : &pending_load, true, true, pending_launch->launch_callback);
        if (materialize_result < 0)
            return RET_ERROR(materialize_result);
        {
            const std::lock_guard lock(processes->mutex);
            std::erase_if(processes->pending_shell_launches, [app_id](const auto &launch) { return launch.app_id == app_id; });
        }
        if (already_loaded) {
            const auto existing_app = find_secondary_app_by_name(emuenv, title_id);
            if (!existing_app || existing_app->status.process_id != materialize_result) {
                LOG_ERROR("LaunchAppByName2ndStage queued launch for '{}' but could not find process {}",
                    title_id, materialize_result);
                return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
            }
            if (launch_option && launch_option->status
                && !write_appmgr_launch_status(thread->cpu->mem, launch_option->status, existing_app->status)) {
                LOG_ERROR("LaunchAppByName2ndStage could not write existing app status for '{}' at {}",
                    title_id, log_hex(launch_option->status.address()));
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
            LOG_INFO("LaunchAppByName2ndStage handed pending launch for '{}' to existing process {} (app {})",
                title_id, materialize_result, log_hex(existing_app->status.app_id));
            return materialize_result;
        }
    }
    const std::lock_guard launch_lock(processes->launch_mutex);
    bool needs_activation = false;
    SceUID process_id = 0;
    std::vector<CallbackPtr> launch_callbacks;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &process) { return app_id != 0 && process->app_id == app_id; });
        if (it == processes->processes.end())
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        if ((*it)->state == SecondaryProcess::State::starting)
            return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
        if ((*it)->state == SecondaryProcess::State::start_failed)
            return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
        if ((*it)->state == SecondaryProcess::State::started)
            needs_activation = true;
        else if ((*it)->state != SecondaryProcess::State::created) {
            LOG_ERROR("LaunchAppByName2ndStage received app {} in state {}", log_hex(app_id), static_cast<int>((*it)->state));
            return static_cast<int>(SCE_APPMGR_ERROR_STATE);
        }
        process_id = (*it)->pid;
    }

    if (!needs_activation) {
        const int budget_result = appmgr_arbitrate_launch_budget(emuenv, thread_id, app_id,
            budget_type, launch_request.process_attr, launch_request.enlarge_game_memory_size,
            "LaunchAppByName2ndStage");
        if (budget_result < 0)
            return budget_result;
    }

    SceUID started_app_id = app_id;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &process) { return app_id != 0 && process->app_id == app_id; });
        if (it == processes->processes.end())
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        if ((*it)->state == SecondaryProcess::State::starting)
            return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
        if ((*it)->state == SecondaryProcess::State::start_failed)
            return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
        if ((*it)->state == SecondaryProcess::State::started) {
            LOG_DEBUG("LaunchAppByName2ndStage activating already-started app {}", log_hex(app_id));
            needs_activation = true;
            process_id = (*it)->pid;
            launch_callbacks = std::move((*it)->launch_callbacks);
        } else if ((*it)->state != SecondaryProcess::State::created) {
            LOG_ERROR("LaunchAppByName2ndStage received app {} in state {}", log_hex(app_id), static_cast<int>((*it)->state));
            return static_cast<int>(SCE_APPMGR_ERROR_STATE);
        } else {
            process_id = (*it)->pid;
            started_app_id = app_id | 0x1000;
            if (started_app_id == app_id) {
                LOG_ERROR("LaunchAppByName2ndStage received app {} with the started-app ID bit already set", log_hex(app_id));
                return static_cast<int>(SCE_APPMGR_ERROR_STATE);
            }
            if (std::ranges::any_of(processes->processes, [started_app_id](const auto &process) {
                    return process->app_id == started_app_id;
                })) {
                LOG_ERROR("LaunchAppByName2ndStage cannot assign duplicate app ID {}", log_hex(started_app_id));
                return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
            }
            const size_t required_events = 1 + ((launch_request.process_attr & 1) != 0);
            if (processes->shell_events.size() + processes->reserved_shell_events > 180 - required_events) {
                LOG_ERROR("LaunchAppByName2ndStage has no free Shell event slot");
                return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
            }
            const auto previous_launch_status = (*it)->launch_status;
            const bool previous_budget_type_resolved = (*it)->budget_type_resolved;
            const auto previous_identity = emuenv.kernel.get_process_identity((*it)->mem);
            if (!previous_identity
                || !emuenv.kernel.set_process_identity_budget((*it)->mem, process_budget_type_for_launch(budget_type))) {
                LOG_ERROR("LaunchAppByName2ndStage could not set the {} process budget for app {}",
                    budget_type == AppMgrBudgetType::mini ? "MINI" : budget_type == AppMgrBudgetType::system ? "SYSTEM"
                                                                                                             : "GAME",
                    log_hex(app_id));
                return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
            }
            (*it)->app_id = started_app_id;
            (*it)->launch_status.app_id = started_app_id;
            (*it)->launch_status.budget_type = static_cast<SceUInt8>(budget_type);
            (*it)->launch_status.process_attr = launch_request.process_attr;
            (*it)->launch_status.infobar = launch_request.infobar;
            (*it)->launch_status.launch_argument_marker = launch_request.launch_argument_marker;
            (*it)->launch_status.launch_origin = static_cast<SceUInt8>(launch_request.launch_origin);
            std::copy(launch_request.proxy_app_name.begin(), launch_request.proxy_app_name.end(),
                (*it)->launch_status.bgm_proxy_app_name);
            (*it)->budget_type_resolved = true;
            const auto status = make_secondary_app_status(**it);
            if (launch_option && launch_option->status
                && !write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status.status)) {
                (*it)->app_id = app_id;
                (*it)->launch_status = previous_launch_status;
                (*it)->budget_type_resolved = previous_budget_type_resolved;
                if (!emuenv.kernel.set_process_identity_budget((*it)->mem, previous_identity->budget_type,
                        previous_identity->budget_id))
                    LOG_ERROR("LaunchAppByName2ndStage could not restore the previous process budget for app {}",
                        log_hex(app_id));
                LOG_ERROR("LaunchAppByName2ndStage received an invalid status output at {}", log_hex(launch_option->status.address()));
                return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
            launch_callbacks = std::move((*it)->launch_callbacks);
            processes->reserved_shell_events += required_events;
        }
    }

    if (!needs_activation) {
        LOG_INFO("LaunchAppByName2ndStage dispatching {} launch callbacks for process {}",
            launch_callbacks.size(), process_id);
        appmgr_notify_launch_callbacks(emuenv, std::move(launch_callbacks), process_id, "LaunchAppByName2ndStage");

        {
            const std::lock_guard lock(processes->mutex);
            --processes->reserved_shell_events;
            SceAppMgrShellEvent loaded_event{};
            loaded_event.event = 2;
            loaded_event.data.loaded.process_id = process_id;
            loaded_event.data.loaded.app_id = started_app_id;
            appmgr_queue_shell_event(*processes, loaded_event);
        }
    }

    if (needs_activation) {
        if (!launch_callbacks.empty()) {
            LOG_INFO("LaunchAppByName2ndStage dispatching {} launch callbacks for already-started process {}",
                launch_callbacks.size(), process_id);
            appmgr_notify_launch_callbacks(emuenv, std::move(launch_callbacks), process_id, "LaunchAppByName2ndStage");
        }
        const int result = appmgr_activate_app(emuenv, started_app_id);
        if (result < 0)
            return result;

        if (launch_option && launch_option->status) {
            const auto status = find_secondary_app_by_id(emuenv, started_app_id);
            if (!status || !write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status->status)) {
                LOG_ERROR("LaunchAppByName2ndStage could not write status for app {}", log_hex(started_app_id));
                return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
        }
    } else if (launch_request.process_attr & 1) {
        appmgr_start_background_app(emuenv, thread_id, started_app_id, true, "LaunchAppByName2ndStage");
    }
    return process_id;
}

SceInt32 appmgr_start_secondary_process(EmuEnvState &emuenv, SecondaryProcess &process) {
    if (!process.preloads_started) {
        const auto modules = emuenv.kernel.get_process_start_modules(process.mem, process.main_module_id);
        if (!modules) {
            LOG_ERROR("Cannot start preloaded modules for process {}", process.pid);
            return SCE_KERNEL_ERROR_ERROR;
        }
        // Preloaded module entry points may call back into the main executable's imports.
        const auto &main = modules->main.module();
        if (const int error = link_module(emuenv.kernel, process.mem, *main); error < 0) {
            LOG_ERROR("Failed to link main executable {} for process {}: {}", main->info.module_name, process.pid, log_hex(error));
            return error;
        }
        for (const auto &module : modules->preloaded) {
            const auto lease = emuenv.kernel.acquire_module_start(process.mem, module);
            if (!lease) {
                LOG_ERROR("Preloaded module {} disappeared from process {}", module->info.modid, process.pid);
                return SCE_KERNEL_ERROR_ERROR;
            }
            const auto result = start_module(emuenv, *module);
            if (!result) {
                LOG_ERROR("Preloaded module {} failed to start in process {}: {}", module->info.module_name, process.pid, log_hex(result.error()));
                return SCE_KERNEL_ERROR_ERROR;
            }
        }
        process.preloads_started = true;
    }
    const ThreadStatePtr main_thread = emuenv.kernel.get_thread(process.main_thread_id);
    if (!main_thread) {
        LOG_ERROR("Cannot start process {} without its main thread", process.pid);
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    schedule_proc_event_create_callback(emuenv, main_thread, process.pid);
    const SceInt32 result = emuenv.kernel.start_process_main_thread(main_thread, process.arguments);
    if (result >= 0 && emuenv.app.secondary_process_started_callback)
        emuenv.app.secondary_process_started_callback(process.pid, process.path, process.title_id, process.title_name,
            process.sfo ? &*process.sfo : nullptr);
    return result;
}

int appmgr_destroy_app_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool pending_only, const char *export_name, SceInt32 exit_reason, bool relaunch_pending) {
    return appmgr_destroy_secondary_process(emuenv, thread_id, app_id, pending_only, export_name, exit_reason,
        relaunch_pending);
}

int appmgr_destroy_app_by_app_id_for_system(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool is_system_program, const char *export_name) {
    if (!is_system_program)
        return RET_ERROR(SCE_APPMGR_ERROR_PERMISSION);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    bool target_is_caller = false;
    {
        const std::lock_guard lock(processes->mutex);
        target_is_caller = std::ranges::any_of(processes->processes, [&](const auto &process) {
            return app_id != 0 && process->app_id == app_id && &process->mem == &thread->cpu->mem;
        });
    }
    if (target_is_caller) {
        const int result = appmgr_queue_secondary_process_exit(emuenv, thread_id, true);
        if (result < 0)
            return RET_ERROR(result);
        thread->exit(0);
        return 0;
    }
    return appmgr_destroy_secondary_process(emuenv, thread_id, app_id, false, export_name, 0, false, true);
}

static int appmgr_launch_app_by_path_internal(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path,
    Ptr<const char> title_id, SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr,
    Ptr<const void> option, const char *export_name, SceUInt32 launch_mode, bool queue_launch_by_name_event,
    bool allow_firmware_caller, SecondaryProcessLoadExec *relaunch, bool allow_option_flags, bool budget_size_known,
    CallbackPtr launch_callback) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    LOG_INFO("{} appmgr_launch_app_by_path arguments: thread_id={}, path='{}', title_id='{}', budget_size={} (known={}), "
             "param='{}', process_attr={}, option={}, launch_mode={}, queue_launch_by_name_event={}, "
             "allow_firmware_caller={}, relaunch={}, allow_option_flags={}",
        export_name, thread_id, appmgr_mount_log_string(thread->cpu->mem, path, 292),
        appmgr_mount_log_string(thread->cpu->mem, title_id, 32), log_hex(budget_size), budget_size_known,
        appmgr_mount_log_string(thread->cpu->mem, param, 1023), log_hex(process_attr), log_hex(option.address()),
        log_hex(launch_mode), queue_launch_by_name_event, allow_firmware_caller, relaunch != nullptr, allow_option_flags);
    const auto caller = emuenv.kernel.get_process_identity(thread->cpu->mem);
    if (!caller || (!caller->is_shell() && !(allow_firmware_caller && caller->is_firmware_app()))) {
        LOG_ERROR("{} caller is not allowed to launch apps", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
    const auto caller_name_separator = caller->app_path.rfind('/');
    const std::string source_app_name = caller->is_shell()
        ? emuenv.io.title_id
        : (caller_name_separator == std::string::npos ? std::string{} : caller->app_path.substr(caller_name_separator + 1));
    std::string self_path;
    std::string name;
    if (!read_mount_string(thread->cpu->mem, path, 291, self_path)
        || !read_mount_string(thread->cpu->mem, title_id, 31, name) || name.empty()) {
        LOG_ERROR("{} received an invalid path or application name", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    const auto separator = self_path.rfind('/');
    const bool ux0_app = relaunch ? relaunch->ux0_app : appmgr_is_basic_app_launch(self_path, "ux0", name);
    const bool pd0_app = relaunch ? relaunch->pd0_app : appmgr_is_basic_app_launch(self_path, "pd0", name);
    const bool firmware_app = relaunch ? relaunch->firmware_app : self_path.starts_with("vs0:") || pd0_app;
    const bool valid_relaunch_path = relaunch
        && name == relaunch->title_id
        && self_path.starts_with(relaunch->app_path + "/")
        && self_path.find("..") == std::string::npos;
    if ((!relaunch && (!firmware_app && !ux0_app))
        || (relaunch && (!valid_relaunch_path || (!firmware_app && !ux0_app)))
        || separator == std::string::npos || separator <= 4 || separator + 1 == self_path.size()
        || self_path.find("..") != std::string::npos) {
        LOG_ERROR("{} cannot create a process for '{}'", export_name, self_path);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
    }
    std::string launch_param;
    if (param && !read_mount_string(thread->cpu->mem, param, 1023, launch_param)) {
        LOG_ERROR("{} received an invalid or oversized launch parameter", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }

    LOG_DEBUG("{} self path: {}, title ID: {}, launch param: '{}'", export_name, self_path, name, launch_param);

    if (process_attr & ~APPMGR_PROCESS_ATTR_MASK) {
        LOG_ERROR("{} received unsupported process attributes {}", export_name, log_hex(process_attr));
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
    std::optional<AppMgrLaunchOption> launch_option;
    if (option) {
        launch_option = read_appmgr_launch_option(thread->cpu->mem, option);
        if (!launch_option) {
            LOG_ERROR("{} received an invalid option block at {}", export_name, log_hex(option.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        LOG_DEBUG("{} option: size {}, flags {}, status {}, param result {}, physical {}, infobar {}/{}/{}, marker {}, origin {}, common dialog {}, extra memory {}",
            export_name, log_hex(launch_option->size), log_hex(launch_option->flags), log_hex(launch_option->status.address()),
            log_hex(launch_option->param_result.address()), log_hex(launch_option->physical_contiguous_size),
            launch_option->infobar.visibility, launch_option->infobar.color, launch_option->infobar.transparency,
            log_hex(launch_option->launch_argument_marker), log_hex(launch_option->launch_origin),
            launch_option->use_common_dialog, launch_option->enlarge_game_memory_size);
        if (!appmgr_launch_option_supported(*launch_option, allow_option_flags)) {
            LOG_ERROR("{} requested unsupported non-default options", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }
        if (launch_option->launch_argument_marker || launch_option->launch_origin)
            LOG_WARN("{} argument marker and launch origin are not yet emulated", export_name);
    }

    AppMgrLaunchRequest launch_request = make_appmgr_launch_request(self_path,
        budget_size_known ? std::optional{ budget_size } : std::nullopt, process_attr,
        launch_option ? &*launch_option : nullptr);
    if (relaunch && !budget_size_known)
        launch_request.budget_type = static_cast<AppMgrBudgetType>(relaunch->launch_status.budget_type);
    LOG_INFO("{} physical contiguous size for '{}' is {} (launch option {})",
        export_name, name, log_hex(launch_request.physical_contiguous_size),
        launch_option ? "present" : "absent");
    if (launch_request.physical_contiguous_size)
        LOG_WARN("{} ignores requested physical contiguous memory {} for '{}' because it is not emulated",
            export_name, log_hex(launch_request.physical_contiguous_size), name);
    if (launch_request.use_common_dialog)
        LOG_WARN("{} cannot reserve Common Dialog budget memory for '{}' because process budgets are not emulated", export_name, name);
    if (launch_request.budget_size && *launch_request.budget_size != 0)
        LOG_WARN("{} records the process budget class but does not emulate its memory allocation: {}",
            export_name, log_hex(*launch_request.budget_size));

    auto &processes = *emuenv.kernel.obj_store.get<AppMgrProcesses>();
    const std::lock_guard launch_lock(processes.launch_mutex);
    std::unique_lock process_lock(processes.mutex);
    for (const auto &existing : processes.processes) {
        if (existing->title_id != name)
            continue;

        if (existing->state == SecondaryProcess::State::created) {
            std::vector<std::string> arguments;
            try {
                if (param)
                    arguments.push_back(launch_param);
                if (launch_callback)
                    existing->launch_callbacks.push_back(std::move(launch_callback));
            } catch (const std::bad_alloc &) {
                LOG_ERROR("{} could not update pending launch data for '{}'", export_name, name);
                return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
            }
            existing->launch_param = std::move(launch_param);
            existing->arguments = std::move(arguments);
            LOG_INFO("{} updated pending launch for '{}' on process {}", export_name, name, existing->pid);
            return existing->pid;
        }

        if (existing->state != SecondaryProcess::State::started || (!queue_launch_by_name_event && !param)) {
            LOG_ERROR("{} cannot relaunch '{}' while process {} is in state {}",
                export_name, name, existing->pid, static_cast<unsigned>(existing->state));
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }
        if (queue_launch_by_name_event && processes.shell_events.size() + processes.reserved_shell_events >= 180) {
            LOG_ERROR("{} has no free Shell event slot for relaunching '{}'", export_name, name);
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }

        try {
            existing->pending_launch_params.push_back(std::move(launch_param));
            if (queue_launch_by_name_event) {
                SceAppMgrShellEvent launch_event{};
                launch_event.event = 6;
                launch_event.data.launch_by_name.app_ids[0] = existing->app_id;
                launch_event.data.launch_by_name.app_ids[1] = existing->app_id;
                try {
                    appmgr_queue_shell_event(processes, launch_event);
                } catch (const std::bad_alloc &) {
                    existing->pending_launch_params.pop_back();
                    throw;
                }
            }
        } catch (const std::bad_alloc &) {
            LOG_ERROR("{} could not queue relaunch for '{}'", export_name, name);
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        existing->events.queue_launch_param();
        LOG_INFO("{} queued launch parameter for '{}' on process {} with parameter '{}' (Shell launch event={})",
            export_name, name, existing->pid, existing->pending_launch_params.back(), queue_launch_by_name_event);
        const SceUID existing_pid = existing->pid;
        if (launch_callback) {
            process_lock.unlock();
            appmgr_notify_launch_callback(emuenv, launch_callback, existing_pid, export_name);
        }
        return existing_pid;
    }

    if (!queue_launch_by_name_event && !relaunch) {
        if (!launch_request.budget_type) {
            LOG_ERROR("{} cannot immediately launch '{}' without a known budget size", export_name, name);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        }
        process_lock.unlock();
        const int budget_result = appmgr_arbitrate_launch_budget(emuenv, thread_id, 0,
            *launch_request.budget_type, launch_request.process_attr, launch_request.enlarge_game_memory_size,
            export_name);
        if (budget_result < 0)
            return RET_ERROR(budget_result);
        process_lock.lock();
    }

    const char *diagnostic = std::getenv("VITA3K_EXPERIMENTAL_START_SECONDARY");
    const bool diagnostic_start = !relaunch && launch_request.budget_type && diagnostic
        && std::strcmp(diagnostic, "1") == 0;
    const size_t required_shell_events = (queue_launch_by_name_event && diagnostic_start ? 2 : 1)
        + (diagnostic_start || (process_attr & 1) ? 1 : 0);
    const size_t consumed_pending_slots = relaunch
        ? static_cast<size_t>(std::ranges::count_if(processes.pending_shell_launches, [relaunch](const auto &launch) {
              return launch.app_id == relaunch->app_id;
          }))
        : 0;
    const size_t reserved_app_count = processes.processes.size() + processes.pending_shell_launches.size() - consumed_pending_slots;
    if (reserved_app_count >= 19
        || processes.shell_events.size() + processes.reserved_shell_events + required_shell_events > 180) {
        LOG_ERROR("{} has no free application slot or Shell event slot", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
    }

    auto process = std::make_unique<SecondaryProcess>();
    if (launch_callback) {
        try {
            process->launch_callbacks.push_back(std::move(launch_callback));
        } catch (const std::bad_alloc &) {
            LOG_ERROR("{} could not retain a launch callback for '{}'", export_name, name);
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
    }
    process->path = launch_request.app_path;
    process->title_id = name;
    try {
        if (param)
            process->pending_app_params.push_back({ launch_param, source_app_name });
        else if (relaunch && !relaunch->launch_param.empty())
            process->pending_app_params.push_back({ relaunch->launch_param, source_app_name });
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{} could not retain launch parameter for '{}', sent by '{}'", export_name, name, source_app_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (relaunch) {
        process->arguments = std::move(relaunch->arguments);
        process->launch_param = std::move(relaunch->launch_param);
    } else if (param) {
        process->arguments.push_back(launch_param);
    }
    if (!relaunch)
        process->launch_param = std::move(launch_param);
    process->io.app_path = relaunch ? relaunch->app_path : self_path.substr(0, separator);
    process->io.title_id = name;
    process->io.user_id = relaunch ? std::move(relaunch->user_id) : emuenv.io.user_id;
    process->io.user_name = relaunch ? std::move(relaunch->user_name) : emuenv.io.user_name;
    process->io.redirect_stdio = relaunch ? relaunch->redirect_stdio : emuenv.io.redirect_stdio;
    init_device_paths(process->io, emuenv.vita_fs_path);
    process->io.stdio_fds = {
        open_file(process->io, "tty0:", SCE_O_RDONLY, 0, emuenv.vita_fs_path, export_name),
        open_file(process->io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, export_name),
        open_file(process->io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, export_name),
    };
    const std::string sfo_path = process->io.app_path + "/sce_sys/param.sfo";
    vfs::FileBuffer sfo_buffer;
    SfoFile process_sfo{};
    if (read_file_to_buffer(process->io, sfo_path.c_str(), emuenv.vita_fs_path, sfo_buffer, export_name)
        && sfo::load(process_sfo, sfo_buffer)) {
        process->sfo = std::move(process_sfo);
        sfo::SfoAppInfo process_app_info;
        if (sfo::get_param_info(process_app_info, sfo_buffer, emuenv.cfg.sys_lang)) {
            process->title_name = std::move(process_app_info.app_title);
            process->io.content_id = std::move(process_app_info.app_content_id);
        } else {
            LOG_ERROR("{} could not read application title from '{}'", export_name, sfo_path);
        }
        process->io.safe_memory_size = sfo::safe_memory_size(*process->sfo);
    } else {
        LOG_ERROR("{} could not load application parameters from '{}'", export_name, sfo_path);
        if (ux0_app)
            return RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
    }
    if (ux0_app || process->sfo) {
        const auto addcont_id = appmgr_addcont_id(*process->sfo);
        if (!addcont_id) {
            LOG_ERROR("{} has no valid addcont identifier for '{}'", export_name, name);
            if (ux0_app)
                return RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
        } else {
            process->io.addcont = *addcont_id;
            process->io.device_paths.addcont0 = "addcont/" + *addcont_id;
        }
        const auto savedata_id = appmgr_savedata_id(*process->sfo);
        if (!savedata_id) {
            LOG_ERROR("{} has no valid savedata identifier for '{}'", export_name, name);
            if (ux0_app)
                return RET_ERROR(SCE_APPMGR_ERROR_APP_PARAM_READ);
        } else {
            const auto &savedata = *savedata_id;
            const auto savedata_key = string_utils::toupper(savedata);
            if (emuenv.io.user_id == process->io.user_id && string_utils::toupper(emuenv.io.savedata) == savedata_key) {
                LOG_ERROR("{} cannot mount savedata '{}' already used by the primary process", export_name, savedata);
                return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
            }
            for (const auto &existing : processes.processes) {
                if (string_utils::toupper(existing->io.savedata) == savedata_key && existing->io.user_id == process->io.user_id) {
                    LOG_ERROR("{} cannot mount savedata '{}' already used by process {}", export_name, savedata, existing->pid);
                    return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
                }
            }
            process->io.savedata = savedata;
            if (!init_savedata_app_path(process->io, emuenv.vita_fs_path,
                    [&emuenv] { return app::get_savedata_identity(emuenv.vita_fs_path, emuenv.regmgr); })) {
                LOG_ERROR("{} could not mount savedata for '{}'", export_name, name);
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
            process->apputil.io = &process->io;
        }
    }
    std::array<uint8_t, 16> license_key{};
    bool use_license_key = ux0_app;
    std::string content_id;
    fs::path license_file;
    if ((ux0_app && name.starts_with("PCS")) || pd0_app) {
        const bool valid_content_id = process->sfo
            && sfo::get_data_by_key(content_id, *process->sfo, "CONTENT_ID")
            && content_id.size() == 36
            && std::ranges::all_of(content_id, [](unsigned char ch) {
                   return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
               });
        if (valid_content_id) {
            const auto license_directory = emuenv.vita_fs_path / (pd0_app ? "pd0" : "ux0") / "license" / "app" / name;
            const auto license_path = find_license_for_content_id(license_directory, content_id);
            SceNpDrmLicense license{};
            if (license_path && open_license(*license_path, license)) {
                license_file = *license_path;
                const auto end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
                if (std::string_view(std::begin(license.content_id), end) != content_id) {
                    LOG_WARN("{} RIF '{}' does not match content ID '{}'", export_name, *license_path, content_id);
                    if (pd0_app)
                        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
                } else {
                    if (!is_no_npdrm_fake_aid(license.account_id)) {
                        SceInt32 npdrm_error = SCE_KERNEL_ERROR_ERROR;
                        const auto derived_key = get_native_rif_key(emuenv, *thread, license, export_name, npdrm_error);
                        if (!derived_key)
                            return RET_ERROR(npdrm_error);
                        license_key = *derived_key;
                    } else {
                        std::copy(std::begin(license.key1), std::end(license.key1), license_key.begin());
                    }
                    use_license_key = true;
                    LOG_INFO("{} obtained the SELF license key for '{}' from '{}'", export_name, name, *license_path);
                }
            } else {
                LOG_WARN("{} could not read a matching RIF for '{}'", export_name, name);
                if (pd0_app)
                    return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
            }
        } else {
            LOG_WARN("{} has no valid content ID for '{}'", export_name, name);
            if (pd0_app)
                return RET_ERROR(SCE_APPMGR_ERROR_INVALID_LICENSE);
        }
        if (ux0_app && !use_license_key)
            LOG_WARN("{} using the default SELF key for '{}'", export_name, name);
    }
    if (pd0_app) {
        if (!vfs::mount_application_game_data(process->io,
                emuenv.vita_fs_path / "pd0" / "app" / name, license_file, content_id, license_key)) {
            LOG_ERROR("{} could not mount decrypted firmware application data for '{}'", export_name, name);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    }
    if (ux0_app && !vfs::mount_application_game_data(process->io, emuenv.vita_fs_path / "ux0" / "app" / name, license_file, content_id, license_key)) {
        LOG_ERROR("{} could not mount game data for '{}'", export_name, name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!init(process->mem, true)) {
        LOG_ERROR("{} could not initialize memory for '{}'", export_name, name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    process->mem.trace_np_activity_post_status = emuenv.mem.trace_np_activity_post_status;
    process->mem.trace_promoter_util = emuenv.mem.trace_promoter_util;
    emuenv.set_np_activity_post_status_callback(process->mem, process->io);

    const auto cleanup = [&] {
        emuenv.kernel.stop_threads_in_address_space(process->mem);
        {
            const std::lock_guard<std::mutex> lock(emuenv.gxm.process_states_mutex);
            if (emuenv.gxm.process_states.contains(&process->mem)) {
                LOG_WARN("{} retains failed process '{}' with active GXM state until session shutdown", export_name, name);
                processes.processes.push_back(std::move(process));
                return;
            }
        }
        appmgr_release_process_state(emuenv, process->mem);
        if (!emuenv.kernel.release_thread_address_space(process->mem)) {
            LOG_ERROR("{} could not release failed process '{}'; retaining its memory until session shutdown", export_name, name);
            processes.processes.push_back(std::move(process));
        }
    };

    if (!emuenv.kernel.register_process_identity(process->mem, {
                                                                   .app_path = process->io.app_path,
                                                                   .self_name = fs_utils::path_to_utf8(fs::path(ux0_app ? "eboot.bin" : self_path).filename()),
                                                                   .self_license_key = use_license_key ? std::optional{ license_key } : std::nullopt,
                                                                   .enlarge_game_memory_size = launch_request.enlarge_game_memory_size,
                                                               })
        || !init_exported_vars(emuenv, process->mem)) {
        LOG_ERROR("{} could not initialize process '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    const std::string module_path = pd0_app
        ? "app0:eboot.bin"
        : ux0_app
        ? (relaunch ? "app0:/" + relaunch->relative_self_path : "app0:eboot.bin")
        : self_path;
    process->main_module_id = load_module(emuenv, process->mem, process->io,
        module_path, use_license_key ? license_key.data() : nullptr, true, 0, false, SCE_KERNEL_MODULE_FLAG_MAIN);
    if (process->main_module_id < 0) {
        const int error = process->main_module_id;
        LOG_ERROR("{} could not load '{}'", export_name, self_path);
        cleanup();
        return RET_ERROR(error);
    }
    const auto module = emuenv.kernel.find_module(process->mem, process->main_module_id);
    const auto identity = emuenv.kernel.get_process_identity(process->mem);
    if (!module || !identity || !module->info.start_entry) {
        LOG_ERROR("{} could not prepare the main module for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    process->self_eboot_param = identity->self_eboot_param;
    const AppMgrBudgetType budget_type = launch_request.budget_type.value_or(AppMgrBudgetType::mini);
    process->budget_type_resolved = launch_request.budget_type.has_value();
    if (launch_request.budget_type) {
        const ProcessBudgetType process_budget_type = process_budget_type_for_launch(*launch_request.budget_type);
        if (!emuenv.kernel.set_process_identity_budget(process->mem, process_budget_type)) {
            LOG_ERROR("{} could not assign the {} process budget for '{}'", export_name,
                process_budget_type == ProcessBudgetType::mini ? "MINI" : process_budget_type == ProcessBudgetType::system ? "SYSTEM"
                                                                                                                           : "GAME",
                name);
            cleanup();
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    }
    configure_process_io_access(process->io, emuenv.kernel, process->mem, module->auth_id);
    if (!preload_process_modules(emuenv, process->mem, process->io, use_license_key ? license_key.data() : nullptr)) {
        LOG_ERROR("{} could not preload modules for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    auto main_thread = emuenv.kernel.create_process_main_thread(process->mem, name.c_str(), module->info.start_entry);
    if (!main_thread) {
        LOG_ERROR("{} could not create the main thread for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    process->pid = identity->pid;
    if (ux0_app)
        LOG_INFO("{}: AppMgr mounted application game data for '{}' in process {}", export_name, name, process->pid);
    process->main_thread_id = main_thread->id;
    // Drop the launch-local reference before publishing; teardown can release MemState as soon as the process is visible.
    main_thread = {};
    if (relaunch) {
        process->initial_app_id = relaunch->initial_app_id;
        process->app_id = relaunch->app_id;
    } else {
        process->initial_app_id = static_cast<SceUID>((processes.app_generation << 16) | (2 * (reserved_app_count + 1) + 2));
        process->app_id = queue_launch_by_name_event ? process->initial_app_id : process->initial_app_id | 0x1000;
        processes.app_generation = (processes.app_generation + 1) & 0x7fff;
    }
    const SceUID pid = process->pid;
    const SceUID app_id = process->app_id;
    process->launch_status = relaunch ? relaunch->launch_status
                                      : make_appmgr_launch_status(name, caller->pid, pid, app_id, launch_request);
    process->launch_status.app_id = app_id;
    process->launch_status.process_id = pid;
    process->launch_status.activated = relaunch && relaunch->activated;
    process->launch_status.process_attr = launch_request.process_attr;
    process->launch_status.launch_mode = launch_mode;
    if (diagnostic_start)
        process->state = SecondaryProcess::State::starting;
    else {
        const auto effective_identity = emuenv.kernel.get_process_identity(process->mem);
        LOG_INFO("{} created process {} for '{}' as app {} (budget type {}{}, budget ID {}); waiting for Shell activation",
            export_name, log_hex(pid), name, log_hex(app_id), static_cast<unsigned>(budget_type),
            process->budget_type_resolved ? "" : " pending",
            effective_identity ? log_hex(effective_identity->budget_id) : log_hex(SceUID{ 0 }));
    }
    if (launch_option && launch_option->status) {
        const auto status = make_secondary_app_status(*process);
        if (!write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status.status)) {
            LOG_ERROR("{} received an invalid status output at {}", export_name, log_hex(launch_option->status.address()));
            process->app_id = 0;
            cleanup();
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
    }
    auto *registered_process = process.get();
    processes.processes.push_back(std::move(process));
    if (diagnostic_start) {
        processes.reserved_shell_events += required_shell_events;
        process_lock.unlock();
        const SceInt32 result = appmgr_start_secondary_process(emuenv, *registered_process);
        process_lock.lock();
        if (result < 0) {
            processes.reserved_shell_events -= required_shell_events;
            registered_process->state = SecondaryProcess::State::start_failed;
            registered_process->app_id = 0;
            LOG_ERROR("{} could not start secondary process {}: {}", export_name, pid, log_hex(result));
            process_lock.unlock();
            ThreadHostWait host_wait(thread);
            emuenv.kernel.stop_threads_in_address_space(registered_process->mem);
            return RET_ERROR(result);
        }
        registered_process->state = SecondaryProcess::State::started;
        if (!registered_process->launch_callbacks.empty()) {
            auto launch_callbacks = std::move(registered_process->launch_callbacks);
            process_lock.unlock();
            appmgr_notify_launch_callbacks(emuenv, std::move(launch_callbacks), pid, export_name);
            process_lock.lock();
        }
        if (launch_option && launch_option->status) {
            const auto status = make_secondary_app_status(*registered_process);
            if (!write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status.status)) {
                LOG_ERROR("{} could not update status for started process {}", export_name, pid);
                if (queue_launch_by_name_event) {
                    SceAppMgrShellEvent launch_event{};
                    launch_event.event = 6;
                    launch_event.data.launch_by_name.app_ids[0] = app_id;
                    launch_event.data.launch_by_name.app_ids[1] = app_id;
                    appmgr_queue_shell_event(processes, launch_event);
                }
                SceAppMgrShellEvent loaded_event{};
                loaded_event.event = 2;
                loaded_event.data.loaded.process_id = pid;
                loaded_event.data.loaded.app_id = app_id;
                appmgr_queue_shell_event(processes, loaded_event);
                processes.reserved_shell_events -= required_shell_events;
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
        }
        LOG_WARN("Started secondary process {} in diagnostic mode; unsafe HLE imports stop its thread", pid);
    }
    if (!queue_launch_by_name_event || diagnostic_start) {
        SceAppMgrShellEvent loaded_event{};
        loaded_event.event = 2;
        loaded_event.data.loaded.process_id = pid;
        loaded_event.data.loaded.app_id = app_id;
        appmgr_queue_shell_event(processes, loaded_event);
    }
    if (queue_launch_by_name_event) {
        SceAppMgrShellEvent launch_event{};
        launch_event.event = 6;
        launch_event.data.launch_by_name.app_ids[0] = app_id;
        launch_event.data.launch_by_name.app_ids[1] = app_id;
        appmgr_queue_shell_event(processes, launch_event);
    }
    if (diagnostic_start) {
        SceAppMgrShellEvent running_event{};
        running_event.event = 18;
        appmgr_queue_shell_event(processes, running_event);
    } else if (launch_request.budget_type && (process_attr & 1)) {
        ++processes.reserved_shell_events;
        process_lock.unlock();
        appmgr_start_background_app(emuenv, thread_id, app_id, true, export_name);
    }
    if (diagnostic_start)
        processes.reserved_shell_events -= required_shell_events;
    return pid;
}

int appmgr_launch_app_by_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<const char> title_id,
    SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr, Ptr<const void> option,
    const char *export_name, SceUInt32 launch_mode, bool queue_launch_by_name_event, bool allow_firmware_caller,
    SecondaryProcessLoadExec *relaunch, bool allow_option_flags, bool budget_size_known, CallbackPtr launch_callback) {
    return appmgr_launch_app_by_path_internal(emuenv, thread_id, path, title_id, budget_size, param, process_attr,
        option, export_name, launch_mode, queue_launch_by_name_event, allow_firmware_caller, relaunch, allow_option_flags,
        budget_size_known, std::move(launch_callback));
}

int appmgr_launch_app_by_name_for_shell(EmuEnvState &emuenv, SceUID thread_id, int flags,
    Ptr<const char> name, Ptr<const char> param, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("LaunchAppByNameForShell: unknown thread {}", thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }

    const auto caller = emuenv.kernel.get_process_identity(thread->cpu->mem);
    if (!caller || caller->app_path != "vs0:vsh/shell") {
        LOG_ERROR("LaunchAppByNameForShell requires the Shell process");
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    }

    std::string app_name;
    if (!read_mount_string(thread->cpu->mem, name, 31, app_name) || app_name.empty()
        || !std::ranges::all_of(app_name, [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
           })) {
        LOG_ERROR("LaunchAppByNameForShell received an invalid application name");
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }

    LOG_INFO("LaunchAppByNameForShell flags: {}, name: {}, param: {}",
        log_hex(flags), app_name, log_hex(param.address()));
    std::string launch_param;
    if (param && !read_mount_string(thread->cpu->mem, param, 1023, launch_param)) {
        LOG_ERROR("LaunchAppByNameForShell received an invalid or oversized launch parameter");
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    return appmgr_enqueue_named_launch(emuenv, thread_id, std::move(app_name), std::move(launch_param),
        static_cast<bool>(param), static_cast<SceUInt32>(flags), -1, 0, 0, true, {}, export_name);
}

static int appmgr_enqueue_named_launch(EmuEnvState &emuenv, SceUID thread_id, std::string app_name,
    std::string launch_param, bool has_launch_param, SceUInt32 launch_mode, SceInt32 creator_app_id,
    SceUInt32 eviction_threshold_class, SceUInt32 resume_creator_on_launch_failure, bool shell_only,
    CallbackPtr launch_callback, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller = emuenv.kernel.get_process_identity(thread->cpu->mem);
    const bool authorized = caller && (shell_only ? caller->is_shell() : caller->is_shell() || caller->is_firmware_app());
    if (!authorized) {
        LOG_ERROR("{} caller is not allowed to queue a named launch", export_name);
        return RET_ERROR(shell_only ? SCE_APPMGR_ERROR_NOT_SHELL : SCE_APPMGR_ERROR_INVALID);
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceUID source_pid = *caller_pid;
    SceInt32 source_app_id = 0x1002;
    if (const auto source_app = find_secondary_app_by_pid(emuenv, source_pid))
        source_app_id = source_app->status.app_id;
    if (creator_app_id > 0) {
        if (const auto creator = find_secondary_app_by_id(emuenv, creator_app_id)) {
            source_app_id = creator->status.app_id;
            if (creator->status.process_id > 0)
                source_pid = creator->status.process_id;
        } else {
            LOG_DEBUG("{} creator app {} was not found; using the calling process", export_name, creator_app_id);
        }
    }

    const std::unique_lock launch_lock(processes->launch_mutex);
    const std::lock_guard lock(processes->mutex);
    if (processes->processes.size() + processes->pending_shell_launches.size() >= 19
        || processes->shell_events.size() + processes->reserved_shell_events >= 180) {
        LOG_ERROR("{} has no free application slot or Shell event slot", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
    }
    PendingShellLaunch pending{};
    pending.kind = PendingShellLaunch::Kind::app_name;
    pending.target = std::move(app_name);
    pending.launch_param = std::move(launch_param);
    pending.has_launch_param = has_launch_param;
    pending.launch_callback = std::move(launch_callback);
    pending.eviction_threshold_class = eviction_threshold_class;
    pending.resume_creator_on_launch_failure = resume_creator_on_launch_failure;
    const SceUID app_id = static_cast<SceUID>((processes->app_generation << 16)
        | (2 * (processes->processes.size() + processes->pending_shell_launches.size() + 1) + 2));
    pending.app_id = app_id;
    pending.status.launch_source_process_id = source_pid;
    pending.status.launch_mode = launch_mode;
    pending.status.app_id = app_id;
    pending.status.process_id = app_id;
    pending.status.launch_source_app_id = source_app_id;
    std::copy_n(pending.target.begin(), std::min(pending.target.size(), sizeof(pending.status.app_name)),
        pending.status.app_name);
    SceAppMgrShellEvent launch_event{};
    launch_event.event = 6;
    launch_event.data.launch_by_name.app_ids[0] = app_id;
    launch_event.data.launch_by_name.app_ids[1] = app_id;
    try {
        processes->pending_shell_launches.push_back(std::move(pending));
        try {
            appmgr_queue_shell_event(*processes, launch_event);
        } catch (const std::bad_alloc &) {
            processes->pending_shell_launches.pop_back();
            throw;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{} could not reserve Shell state for named launch", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    processes->app_generation = (processes->app_generation + 1) & 0x7fff;
    LOG_INFO("{} queued named launch '{}' for Shell/LSDB resolution as app {} with mode {} (launch callback present={})",
        export_name, processes->pending_shell_launches.back().target, log_hex(app_id), log_hex(launch_mode),
        static_cast<bool>(processes->pending_shell_launches.back().launch_callback));
    if (eviction_threshold_class != 0)
        LOG_WARN("{} records eviction threshold class {}, but mini-app eviction policy is not emulated",
            export_name, eviction_threshold_class);
    if (resume_creator_on_launch_failure != 0)
        LOG_WARN("{} records resume-creator-on-failure {}, but it is not emulated", export_name,
            resume_creator_on_launch_failure);
    return app_id;
}

static int appmgr_enqueue_uri_launch(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> uri,
    SceUInt32 launch_mode, SceInt32 creator_app_id, SceUInt32 eviction_threshold_class,
    SceUInt32 resume_creator_on_launch_failure, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    constexpr size_t max_uri_length = 1023;
    std::string uri_value;
    if (!read_mount_string(thread->cpu->mem, uri, max_uri_length, uri_value) || uri_value.empty()) {
        LOG_ERROR("{} received an invalid or empty URI", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    }
    LOG_INFO("{} appmgr_enqueue_uri_launch arguments: thread_id={}, uri='{}', launch_mode={}, creator_app_id={}, "
             "eviction_threshold_class={}, resume_creator_on_launch_failure={}",
        export_name, thread_id, uri_value, log_hex(launch_mode), creator_app_id,
        eviction_threshold_class, resume_creator_on_launch_failure);
    if (eviction_threshold_class > 4) {
        LOG_ERROR("{} received unsupported eviction threshold class {}", export_name, eviction_threshold_class);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    SceUID source_pid = *caller_pid;
    SceInt32 source_app_id = 0x1002;
    if (const auto source_app = find_secondary_app_by_pid(emuenv, source_pid))
        source_app_id = source_app->status.app_id;
    if (creator_app_id >= 0) {
        if (const auto creator = find_secondary_app_by_id(emuenv, creator_app_id)) {
            source_app_id = creator->status.app_id;
            if (creator->status.process_id > 0)
                source_pid = creator->status.process_id;
        } else {
            LOG_DEBUG("{} creator app {} was not found; using the calling process", export_name, creator_app_id);
        }
    }
    const std::unique_lock launch_lock(processes->launch_mutex);
    const std::lock_guard lock(processes->mutex);
    if (processes->processes.size() + processes->pending_shell_launches.size() >= 19
        || processes->shell_events.size() + processes->reserved_shell_events >= 180) {
        LOG_ERROR("{} has no free application slot or Shell event slot", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
    }
    PendingShellLaunch pending{};
    pending.kind = PendingShellLaunch::Kind::uri;
    pending.target = std::move(uri_value);
    pending.launch_param = pending.target;
    pending.has_launch_param = true;
    pending.eviction_threshold_class = eviction_threshold_class;
    pending.resume_creator_on_launch_failure = resume_creator_on_launch_failure;
    const SceUID app_id = static_cast<SceUID>((processes->app_generation << 16)
        | (2 * (processes->processes.size() + processes->pending_shell_launches.size() + 1) + 2));
    pending.app_id = app_id;
    pending.status.launch_source_process_id = source_pid;
    pending.status.launch_mode = launch_mode | 0x100000;
    pending.status.app_id = app_id;
    pending.status.process_id = app_id;
    pending.status.launch_source_app_id = source_app_id;
    SceAppMgrShellEvent launch_event{};
    launch_event.event = 6;
    launch_event.data.launch_by_name.app_ids[0] = app_id;
    launch_event.data.launch_by_name.app_ids[1] = app_id;
    try {
        processes->pending_shell_launches.push_back(std::move(pending));
        try {
            appmgr_queue_shell_event(*processes, launch_event);
        } catch (const std::bad_alloc &) {
            processes->pending_shell_launches.pop_back();
            throw;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{} could not reserve Shell state for URI launch", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    processes->app_generation = (processes->app_generation + 1) & 0x7fff;
    LOG_INFO("{} queued URI '{}' for Shell/LSDB resolution as app {} with launch mode {}",
        export_name, processes->pending_shell_launches.back().target, log_hex(app_id), log_hex(launch_mode | 0x100000));
    if (eviction_threshold_class != 0)
        LOG_WARN("{} records eviction threshold class {}, but mini-app eviction policy is not emulated",
            export_name, eviction_threshold_class);
    return 0;
}

int appmgr_launch_app_by_uri(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 flags, Ptr<const char> uri,
    const char *export_name) {
    return appmgr_enqueue_uri_launch(emuenv, thread_id, uri, flags, -1, 0, 0, export_name);
}

int appmgr_launch_app_by_uri2(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> uri,
    Ptr<const void> option, const char *export_name) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    LOG_INFO("{} arguments: thread_id={}, uri='{}', option={}", export_name, thread_id,
        appmgr_mount_log_string(thread->cpu->mem, uri, 1023), log_hex(option.address()));

    SceUInt32 launch_mode = 0;
    SceInt32 creator_app_id = -1;
    SceUInt32 eviction_threshold_class = 0;
    SceUInt32 resume_creator_on_launch_failure = 0;
    CallbackPtr launch_callback;
    CallbackPtr param_callback;
    ThreadStatePtr launch_callback_owner;
    ThreadStatePtr param_callback_owner;
    if (option) {
        AppMgrLaunchAppByNameOption launch_option{};
        const GuestMemoryRange range{ option.address(), sizeof(launch_option) };
        const uint64_t pin = pin_guest_memory(thread->cpu->mem, std::span(&range, 1));
        if (!pin) {
            LOG_ERROR("{} received an invalid option block at {}", export_name, log_hex(option.address()));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        auto *option_bytes = reinterpret_cast<uint8_t *>(&launch_option);
        for (size_t i = 0; i < sizeof(launch_option); ++i)
            option_bytes[i] = *Ptr<const uint8_t>(option.address() + static_cast<Address>(i)).get(thread->cpu->mem);
        unpin_guest_memory(thread->cpu->mem, pin);

        if (std::ranges::any_of(launch_option.reserved_tail, [](int8_t byte) { return byte != 0; })) {
            LOG_ERROR("{} received nonzero reserved-tail option fields", export_name);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
        }
        launch_mode = launch_option.launch_mode;
        if (launch_mode & 0x40000)
            creator_app_id = launch_option.creator_app_id;
        eviction_threshold_class = launch_option.eviction_threshold_class;
        resume_creator_on_launch_failure = launch_option.resume_creator_on_launch_failure;
        LOG_INFO("{} parsed options: launch_mode={}, creator_app_id={}, launch_callback_id={}, param_callback_id={}, "
                 "eviction_threshold_class={}, resume_creator_on_launch_failure={}",
            export_name, log_hex(launch_mode), creator_app_id, launch_option.launch_callback_id,
            launch_option.param_callback_id, eviction_threshold_class, resume_creator_on_launch_failure);

        const auto resolve_callback = [&](SceUID callback_id, CallbackPtr &callback, ThreadStatePtr &owner) {
            if (callback_id <= 0)
                return true;
            callback = emuenv.kernel.objects.find<Callback>(callback_id);
            owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
            return owner && owner->cpu && &owner->cpu->mem == &thread->cpu->mem;
        };
        if (!resolve_callback(launch_option.launch_callback_id, launch_callback, launch_callback_owner)
            || !resolve_callback(launch_option.param_callback_id, param_callback, param_callback_owner)) {
            LOG_ERROR("{} received a callback that does not belong to the calling process", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
        }
    }

    const int result = appmgr_enqueue_uri_launch(emuenv, thread_id, uri, launch_mode, creator_app_id,
        eviction_threshold_class, resume_creator_on_launch_failure, export_name);
    if (result < 0)
        return result;
    if (launch_callback)
        launch_callback_owner->notify_callback(*launch_callback, 1, SCE_UID_INVALID_UID);
    if (param_callback)
        param_callback_owner->notify_callback(*param_callback, 0, SCE_UID_INVALID_UID);
    return result;
}

int appmgr_queue_shell_notification(EmuEnvState &emuenv, const SceAppMgrNotificationRequest &request, SceInt32 wait,
    bool trc_check_notify_enabled, const char *export_name) {
    if (request.type != 0) {
        LOG_ERROR("{}: invalid Shell notification type {}", export_name, request.type);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID);
    }
    if (!trc_check_notify_enabled)
        return 0;

    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return static_cast<int>(SCE_APPMGR_ERROR_STATE);
    }
    auto &queue = processes->shell_notifications;
    std::unique_lock lock(queue.mutex);
    if (wait != 0) {
        queue.write_slots_available.wait(lock, [&queue] {
            return queue.count < queue.capacity;
        });
    } else if (queue.count >= queue.capacity) {
        return static_cast<int>(SCE_KERNEL_ERROR_SEMA_ZERO);
    }
    queue.buffer[queue.write_index] = request;
    queue.write_index = (queue.write_index + 1) % queue.capacity;
    ++queue.count;
    return 0;
}

static bool write_notification_request(MemState &mem, Ptr<SceAppMgrNotificationRequest> destination,
    const SceAppMgrNotificationRequest &request) {
    const GuestMemoryRange range{ destination.address(), sizeof(request) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return false;
    const auto *bytes = reinterpret_cast<const uint8_t *>(&request);
    for (size_t i = 0; i < sizeof(request); ++i)
        *Ptr<uint8_t>(destination.address() + static_cast<Address>(i)).get(mem) = bytes[i];
    unpin_guest_memory(mem, pin);
    return true;
}

int appmgr_receive_shell_notification(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrNotificationRequest> request) {
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_NOT_SHELL);
    if (!request)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return static_cast<int>(SCE_APPMGR_ERROR_STATE);

    auto &queue = processes->shell_notifications;
    {
        std::lock_guard lock(queue.mutex);
        if (queue.count == 0)
            return static_cast<int>(SCE_APPMGR_ERROR_NO_NOTIFICATION);
        const SceUInt32 read_index = (queue.write_index + queue.capacity - queue.count) % queue.capacity;
        const SceAppMgrNotificationRequest &notification = queue.buffer[read_index];
        const auto *payload = reinterpret_cast<const char *>(notification.payload);
        const auto *end = static_cast<const char *>(std::memchr(payload, '\0', sizeof(notification.payload)));
        const std::string payload_text(payload, end ? end : payload + sizeof(notification.payload));
        LOG_DEBUG("ReceiveNotificationRequestForShell type={}, payload={}", notification.type, payload_text);
        if (!write_notification_request(thread->cpu->mem, request, notification))
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        --queue.count;
    }
    queue.write_slots_available.notify_one();
    return 0;
}

int appmgr_send_shell_notification(EmuEnvState &emuenv, SceUID thread_id, Ptr<const SceAppMgrNotificationRequest> request,
    SceInt32 wait, bool trc_check_notify_enabled, const char *export_name) {
    if (!request)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    const GuestMemoryRange range{ request.address(), sizeof(SceAppMgrNotificationRequest) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    const auto *guest_request = request.get(mem);
    if (!guest_request) {
        unpin_guest_memory(mem, pin);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    }
    SceAppMgrNotificationRequest request_copy{};
    std::memcpy(&request_copy, guest_request, sizeof(request_copy));
    unpin_guest_memory(mem, pin);
    const auto *payload = reinterpret_cast<const char *>(request_copy.payload);
    const auto *end = static_cast<const char *>(std::memchr(payload, '\0', sizeof(request_copy.payload)));
    const std::string payload_text(payload, end ? end : payload + sizeof(request_copy.payload));
    LOG_DEBUG("SendNotificationRequest type={}, payload={}, wait={}", request_copy.type, payload_text, wait);
    return appmgr_queue_shell_notification(emuenv, request_copy, wait, trc_check_notify_enabled, export_name);
}

int appmgr_set_back_render_port_owner(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id) {
    if (!is_shell_caller(emuenv, thread_id))
        return static_cast<int>(SCE_APPMGR_ERROR_SHELL_ONLY);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot set back render port owner without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    const std::lock_guard activation_lock(processes->activation_mutex);
    const std::lock_guard lock(processes->mutex);
    SceUID pid = 0;
    bool kept_suspended_frame = false;
    if (app_id == -1) {
        SceUID current_display_pid = 0;
        {
            const std::lock_guard display_lock(emuenv.display.display_info_mutex);
            current_display_pid = emuenv.display.active_display_pid;
        }
        const auto suspended = std::find_if(processes->processes.begin(), processes->processes.end(),
            [current_display_pid](const auto &process) {
                return process->pid == current_display_pid && process->suspended;
            });
        if (suspended != processes->processes.end()) {
            pid = current_display_pid;
            kept_suspended_frame = true;
        }
    } else {
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &process) {
                return process->app_id && (process->app_id == app_id || (process->state == SecondaryProcess::State::started && process->initial_app_id == app_id));
            });
        if (it == processes->processes.end()) {
            LOG_ERROR("Cannot set back render port owner: app {} was not found", log_hex(app_id));
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        }
        pid = (*it)->pid;
    }
    const bool frame_changed = display::select_process_frame(emuenv.display, pid);
    if (kept_suspended_frame) {
        const std::lock_guard display_lock(emuenv.display.display_info_mutex);
        const auto frame = emuenv.display.process_frames.find(pid);
        if (frame == emuenv.display.process_frames.end() || !frame->second.software_pixels)
            LOG_WARN("Suspended app {} has no captured software back frame", log_hex(pid));
    }
    if (frame_changed || kept_suspended_frame)
        emuenv.renderer->should_display = true;
    return 0;
}

static void set_primary_app_status(EmuEnvState &emuenv, SceAppMgrAppStatus &status, const std::string &title_id, SceUID process_id) {
    const auto identity = emuenv.kernel.get_process_identity(emuenv.mem);
    const bool is_shell = identity && identity->is_shell();
    const AppMgrBudgetType budget_type = !identity || identity->budget_type == ProcessBudgetType::game
        ? AppMgrBudgetType::game
        : identity->budget_type == ProcessBudgetType::mini ? AppMgrBudgetType::mini
                                                           : AppMgrBudgetType::system;
    status = {};
    std::copy_n(title_id.begin(), std::min(title_id.size(), sizeof(status.appName) - 1), status.appName);
    status.appId = 0;
    status.processId = process_id;
    status.activated = find_active_secondary_app(emuenv) ? 0 : 1;
    status.processRunRequested = 1;
    status.budgetType = static_cast<uint8_t>(budget_type);
    status.processAttr = is_shell ? 1 : 0;
    if (!is_shell) {
        status.infobar.visibility = static_cast<uint8_t>(emuenv.appmgr_infobar_visibility.load(std::memory_order_relaxed));
        status.infobar.color = static_cast<uint8_t>(emuenv.appmgr_infobar_color.load(std::memory_order_relaxed));
        status.infobar.transparency = static_cast<uint8_t>(emuenv.appmgr_infobar_transparency.load(std::memory_order_relaxed));
    }
}

static void set_secondary_app_status(SceAppMgrAppStatus &status, const SecondaryAppStatus &app) {
    static_assert(sizeof(status) == sizeof(app.status));
    static_assert(std::is_trivially_copyable_v<SceAppMgrAppStatus> && std::is_trivially_copyable_v<AppMgrLaunchStatus>);
    static_assert(offsetof(SceAppMgrAppStatus, activated) == offsetof(AppMgrLaunchStatus, activated));
    static_assert(offsetof(SceAppMgrAppStatus, processRunRequested) == offsetof(AppMgrLaunchStatus, process_run_requested));
    static_assert(offsetof(SceAppMgrAppStatus, infobar) == offsetof(AppMgrLaunchStatus, infobar));
    static_assert(offsetof(SceAppMgrAppStatus, launchArgumentMarker) == offsetof(AppMgrLaunchStatus, launch_argument_marker));
    static_assert(offsetof(SceAppMgrAppStatus, bgmProxyAppName) == offsetof(AppMgrLaunchStatus, bgm_proxy_app_name));
    static_assert(offsetof(SceAppMgrAppStatus, launchOrigin) == offsetof(AppMgrLaunchStatus, launch_origin));
    static_assert(offsetof(SceAppMgrAppStatus, systemOrientation) == offsetof(AppMgrLaunchStatus, system_orientation));
    std::memcpy(&status, &app.status, sizeof(status));
}

static int write_app_status(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrAppStatus> destination,
    const SceAppMgrAppStatus &status) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!write_guest_memory(caller->cpu->mem, destination.address(), &status, sizeof(status)))
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    return 0;
}

static int read_app_name(MemState &mem, Ptr<const char> source, std::string &name) {
    name.clear();
    for (size_t i = 0; i < sizeof(SceAppMgrAppStatus::appName); ++i) {
        char character = 0;
        if (source.address() > std::numeric_limits<Address>::max() - i)
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        const Address address = source.address() + static_cast<Address>(i);
        if (!is_valid_addr_len(mem, address, sizeof(character)) || !read_guest_memory(mem, address, &character, sizeof(character)))
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        if (!character)
            return 0;
        name.push_back(character);
    }
    return static_cast<int>(SCE_KERNEL_ERROR_NO_MEMORY);
}

int appmgr_get_status_by_app_id(EmuEnvState &emuenv, SceUID thread_id, int id,
    Ptr<SceAppMgrAppStatus> app_status, const char *export_name) {
    if (!app_status)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    SceAppMgrAppStatus status{};
    int result = 0;
    if (id == -3) {
        if (const auto app = find_game_budget_secondary_app(emuenv))
            set_secondary_app_status(status, *app);
        else
            result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
    } else if (id == -4) {
        if (const auto app = find_active_secondary_app(emuenv))
            set_secondary_app_status(status, *app);
        else
            result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
    } else if (id == -2) {
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        if (const auto app = find_secondary_app_by_pid(emuenv, *pid))
            set_secondary_app_status(status, *app);
        else if (emuenv.kernel.is_primary_address_space(caller->cpu->mem))
            set_primary_app_status(emuenv, status, emuenv.io.title_id, *pid);
        else
            result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
    } else if (const auto app = find_secondary_app_by_id(emuenv, id, true)) {
        set_secondary_app_status(status, *app);
    } else if (const auto app = find_unloaded_app_by_id(emuenv, id)) {
        set_secondary_app_status(status, *app);
    } else if (const auto pending = find_pending_shell_launch_by_id(emuenv, id)) {
        set_secondary_app_status(status, SecondaryAppStatus{ pending->status });
    } else if (id == 0 && emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        set_primary_app_status(emuenv, status, emuenv.io.title_id, *pid);
    } else {
        result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
    }
    const int write_result = write_app_status(emuenv, thread_id, app_status, status);
    if (write_result < 0)
        return RET_ERROR(write_result);
    return result < 0 ? RET_ERROR(result) : result;
}

int appmgr_get_status_by_id(EmuEnvState &emuenv, int id, SceAppMgrAppStatus *app_status, const char *export_name) {
    if (!app_status)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    if (const auto app = find_secondary_app_by_id(emuenv, id)) {
        set_secondary_app_status(*app_status, *app);
        LOG_DEBUG("sceAppMgrGetStatusById: app {} PID {}, budget type {}, launch marker {}, activated {}, run requested {}",
            log_hex(app_status->appId), app_status->processId, app_status->budgetType, app_status->launchArgumentMarker,
            app_status->activated, app_status->processRunRequested);
        return 0;
    }
    if (const auto pending = find_pending_shell_launch_by_id(emuenv, id)) {
        set_secondary_app_status(*app_status, SecondaryAppStatus{ pending->status });
        return 0;
    }
    if (const auto app = find_secondary_app_by_pid(emuenv, id)) {
        set_secondary_app_status(*app_status, *app);
        LOG_DEBUG("sceAppMgrGetStatusById: PID {} resolved to app {}, budget type {}, launch marker {}, activated {}, run requested {}",
            app_status->processId, log_hex(app_status->appId), app_status->budgetType, app_status->launchArgumentMarker,
            app_status->activated, app_status->processRunRequested);
        return 0;
    }
    if (const auto app = find_unloaded_app_by_id(emuenv, id)) {
        set_secondary_app_status(*app_status, *app);
        return 0;
    }
    *app_status = {};
    return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
}

int appmgr_get_status_by_name(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> app_name,
    Ptr<SceAppMgrAppStatus> app_status, const char *export_name) {
    if (!app_status)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    SceAppMgrAppStatus status{};
    int result = 0;
    if (app_name) {
        std::string name;
        const int read_result = read_app_name(caller->cpu->mem, app_name, name);
        if (read_result < 0)
            return RET_ERROR(read_result);
        LOG_DEBUG("{}: name {}", export_name, name);
        if (const auto app = find_secondary_app_by_name(emuenv, name))
            set_secondary_app_status(status, *app);
        else if (name == emuenv.io.title_id) {
            if (const auto identity = emuenv.kernel.get_process_identity(emuenv.mem))
                set_primary_app_status(emuenv, status, name, identity->pid);
            else
                result = SCE_KERNEL_ERROR_ERROR;
        } else {
            result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
        }
    } else {
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!pid)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        if (const auto app = find_secondary_app_by_pid(emuenv, *pid))
            set_secondary_app_status(status, *app);
        else if (emuenv.kernel.is_primary_address_space(caller->cpu->mem))
            set_primary_app_status(emuenv, status, emuenv.io.title_id, *pid);
        else
            result = SCE_APPMGR_ERROR_APP_NOT_FOUND;
    }
    const int write_result = write_app_status(emuenv, thread_id, app_status, status);
    if (write_result < 0)
        return RET_ERROR(write_result);
    return result < 0 ? RET_ERROR(result) : result;
}

int appmgr_get_app_param(EmuEnvState &emuenv, SceUID thread_id, Ptr<char> param, const char *export_name) {
    if (!param)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    constexpr size_t app_param_size = 1024;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        const std::optional<std::string> uri = emuenv.take_launch_uri();
        const char *value = uri ? uri->c_str() : "";
        const size_t size = std::min(uri ? uri->size() + 1 : size_t{ 1 }, app_param_size);
        if (!write_guest_memory(mem, param.address(), value, static_cast<uint32_t>(size)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return uri ? 0 : SCE_APPMGR_ERROR_APP_PARAM_READ;
    }

    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    std::string launch_param;
    bool already_read = false;
    bool manual_app = false;
    {
        const std::lock_guard lock(processes->mutex);
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [&mem](const auto &process) { return &process->mem == &mem; });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        manual_app = (*it)->title_id == "NPXS10027";
        already_read = (*it)->launch_param_read;
        if (!already_read) {
            (*it)->launch_param_read = true;
            launch_param = (*it)->launch_param;
        } else if (!(*it)->pending_launch_params.empty()) {
            launch_param = std::move((*it)->pending_launch_params.front());
            (*it)->pending_launch_params.pop_front();
            already_read = false;
        }
    }
    const char *value = launch_param.c_str();
    const size_t size = std::min(launch_param.size() + 1, app_param_size);
    if (!write_guest_memory(mem, param.address(), value, static_cast<uint32_t>(size)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (manual_app)
        LOG_INFO("GetAppParam for NPXS10027 wrote '{}' to {}; already read: {}", launch_param, log_hex(param.address()), already_read);
    return already_read ? SCE_APPMGR_ERROR_APP_PARAM_READ : 0;
}

int appmgr_get_app_param2(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceAppMgrAppParam> app_param,
    bool is_system_program, const char *export_name) {
    if (!is_system_program)
        return RET_ERROR(SCE_APPMGR_ERROR_NOEXEC);
    if (!app_param)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, app_param.address(), sizeof(SceAppMgrAppParam)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceAppMgrAppParam result{};
    if (!write_guest_memory(mem, app_param.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
        [&mem](const auto &process) { return &process->mem == &mem; });
    if (it == processes->processes.end())
        return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
    if ((*it)->pending_app_params.empty())
        return SCE_APPMGR_ERROR_APP_PARAM_READ;

    const AppMgrPendingParam &queued = (*it)->pending_app_params.front();
    std::memcpy(result.param, queued.param.data(), std::min(queued.param.size(), sizeof(result.param) - 1));
    std::memcpy(result.source_app_name, queued.source_app_name.data(),
        std::min(queued.source_app_name.size(), sizeof(result.source_app_name) - 1));
    if (!write_guest_memory(mem, app_param.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    (*it)->pending_app_params.pop_front();
    return 0;
}

std::optional<AppMgrLaunchAppByName2ndStageArgs> read_appmgr_launch_by_name_2nd_stage_args(
    const MemState &mem, Ptr<const AppMgrLaunchAppByName2ndStageArgs> arguments) {
    if (!arguments || !is_valid_addr_len(mem, arguments.address(), sizeof(AppMgrLaunchAppByName2ndStageArgs)))
        return std::nullopt;

    AppMgrLaunchAppByName2ndStageArgs args{};
    auto *bytes = reinterpret_cast<uint8_t *>(&args);
    for (size_t i = 0; i < sizeof(args); ++i)
        bytes[i] = *Ptr<const uint8_t>(arguments.address() + static_cast<Address>(i)).get(mem);
    return args;
}

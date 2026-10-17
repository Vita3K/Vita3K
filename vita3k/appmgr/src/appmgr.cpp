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
#include <io/vfs.h>
#include <kernel/callback.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <modules/module_parent.h>
#include <ngs/state.h>
#include <np/functions.h>
#include <packages/license.h>
#include <packages/sfo.h>
#include <renderer/state.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <vfs/mounts.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace videodec {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

namespace sce_touch {
void release_process_state(ObjectStore &obj_store, MemState &mem);
}

void appmgr_release_process_state(EmuEnvState &emuenv, MemState &mem) {
    ngs::release_process_state(emuenv.ngs, mem);
    release_shared_fb_process_state(emuenv, mem);
    videodec::release_process_state(emuenv.kernel.obj_store, mem);
    sce_touch::release_process_state(emuenv.kernel.obj_store, mem);
}

SecondaryProcess::~SecondaryProcess() {
    suspended_threads.clear();
    netctl.deinit();
    net.deinit();
    io_deinit(io);
    vfs::clear_application_mounts(io);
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
        const auto pending = std::find_if(processes->pending_uri_launches.begin(), processes->pending_uri_launches.end(),
            [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
        if (pending == processes->pending_uri_launches.end())
            return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
        pending->uri = std::move(launch_param);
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
    const std::string executable_name = app_name == "NPXS10016" ? "NPXS10015" : app_name;
    const std::string self_path = "vs0:app/" + executable_name + "/eboot.bin";
    auto path_buffer = alloc_block(mem, static_cast<uint32_t>(self_path.size() + 1), "AppMgr_launch_by_name_path");
    if (!path_buffer)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    if (!write_guest_memory(mem, path_buffer.get(), self_path.c_str(), static_cast<uint32_t>(self_path.size() + 1)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    LOG_INFO("{} launching '{}' from '{}' with parameter '{}' and flags {}", export_name, app_name, self_path,
        launch_param, log_hex(flags));
    const int result = appmgr_launch_app_by_path(emuenv, thread_id, path_buffer.get_ptr<const char>(), name,
        0, param, 0, {}, export_name, static_cast<SceUInt32>(flags), true, true);
    return result < 0 ? result : 0;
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
        if (launch_option.launch_callback_id != 0)
            LOG_DEBUG("{} source process UID {} is represented by the calling process in Path4", export_name,
                log_hex(launch_option.launch_callback_id));
        if (launch_option.param_callback_id != 0
            || ((launch_option.launch_mode & 0x840000) != 0 && launch_option.creator_app_id != 0)
            || launch_option.eviction_threshold_class != 0 || launch_option.resume_creator_on_launch_failure != 0) {
            LOG_ERROR("{} requested launch options that Path4 cannot represent", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
        }
        launch_mode = launch_option.launch_mode;
    }
    const std::string self_path = "vs0:app/" + app_name + "/eboot.bin";
    auto path_buffer = alloc_block(mem, static_cast<uint32_t>(self_path.size() + 1), "AppMgr_launch_by_name2_path");
    if (!path_buffer)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    if (!write_guest_memory(mem, path_buffer.get(), self_path.c_str(), static_cast<uint32_t>(self_path.size() + 1)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    LOG_INFO("{} launching '{}' with parameter '{}'", export_name, app_name, launch_param);
    const int result = appmgr_launch_app_by_path(emuenv, thread_id, path_buffer.get_ptr<const char>(), name,
        0, param, 0, {}, export_name, launch_mode, true, true);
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
            const auto pending = std::find_if(processes->pending_uri_launches.begin(), processes->pending_uri_launches.end(),
                [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
            if (pending == processes->pending_uri_launches.end())
                return static_cast<int>(SCE_APPMGR_ERROR_APP_NOT_FOUND);
            launch_param = pending->uri;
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

    const SceUID fd = open_file(io, sfo_path.c_str(), SCE_O_RDONLY, emuenv.vita_fs_path, export_name);
    if (fd < 0)
        return false;
    vfs::FileBuffer buffer(static_cast<size_t>(stat.st_size));
    const int bytes_read = read_file(buffer.data(), io, fd, static_cast<SceSize>(buffer.size()), export_name);
    close_file(io, fd, export_name);
    sfo::SfoAppInfo info;
    return bytes_read == static_cast<int>(buffer.size())
        && sfo::get_param_info(info, buffer, emuenv.cfg.sys_lang) && info.app_title_id == title_id;
}

int appmgr_convert_vs0_user_drive_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> source_path, Ptr<char> dest_path, int dest_len) {
    if (!source_path || !dest_path)
        return static_cast<int>(SCE_APPMGR_ERROR_NULL_POINTER);
    if (dest_len <= 0)
        return static_cast<int>(SCE_ERROR_ERRNO_EINVAL);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, dest_path.address(), static_cast<SceSize>(dest_len)))
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);

    for (int i = 0; i < dest_len - 1; ++i) {
        if (source_path.address() > std::numeric_limits<Address>::max() - static_cast<Address>(i))
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        const Address source_address = source_path.address() + static_cast<Address>(i);
        const Address destination_address = dest_path.address() + static_cast<Address>(i);
        char character = 0;
        if (!is_valid_addr_len(mem, source_address, sizeof(character))
            || !read_guest_memory(mem, source_address, &character, sizeof(character)))
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        if (!write_guest_memory(mem, destination_address, &character, sizeof(character)))
            return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
        if (!character)
            return 0;
    }
    const char terminator = '\0';
    if (!write_guest_memory(mem, dest_path.address() + static_cast<Address>(dest_len - 1), &terminator, sizeof(terminator)))
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID_POINTER);
    return 0;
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

static std::optional<PendingUriLaunch> find_pending_uri_launch_by_id(EmuEnvState &emuenv, SceUID app_id) {
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes)
        return std::nullopt;
    const std::lock_guard lock(processes->mutex);
    const auto it = std::find_if(processes->pending_uri_launches.begin(), processes->pending_uri_launches.end(),
        [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
    return it == processes->pending_uri_launches.end() ? std::nullopt : std::optional<PendingUriLaunch>(*it);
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
    AppMgrProcessGxmTerminateCallback terminate_gxm, AppMgrModuleUnloadCallback unload_module) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!is_shell_caller(emuenv, thread_id))
        return RET_ERROR(SCE_APPMGR_ERROR_NOT_SHELL);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("{}: AppMgr process state is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!terminate_gxm || !unload_module) {
        LOG_ERROR("{}: process cleanup callback is unavailable", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    const std::lock_guard activation_lock(processes->activation_mutex);
    SecondaryProcess *process = nullptr;
    SceUID process_id = 0;
    {
        const std::lock_guard lock(processes->mutex);
        if (pending_only) {
            const auto pending = std::find_if(processes->pending_uri_launches.begin(), processes->pending_uri_launches.end(),
                [app_id](const auto &launch) { return app_id != 0 && launch.app_id == app_id; });
            if (pending != processes->pending_uri_launches.end()) {
                std::erase_if(processes->shell_events, [app_id](const auto &event) {
                    return event.event == 6 && event.data.launch_by_name.app_ids[0] == app_id;
                });
                processes->pending_uri_launches.erase(pending);
                LOG_DEBUG("{} cancelled pending URI launch {}", export_name, log_hex(app_id));
                return 0;
            }
        }
        const auto it = std::find_if(processes->processes.begin(), processes->processes.end(),
            [app_id](const auto &candidate) { return app_id != 0 && candidate->app_id == app_id; });
        if (it == processes->processes.end())
            return RET_ERROR(SCE_APPMGR_ERROR_APP_NOT_FOUND);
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
        const SceInt32 gxm_result = terminate_gxm(emuenv, process->mem, thread_id);
        if (gxm_result < 0) {
            LOG_ERROR("{}: Could not terminate GXM state while destroying app {}: {}", export_name, log_hex(app_id), log_hex(gxm_result));
            return fail_stopped_process(gxm_result);
        }
    }
    appmgr_release_process_state(emuenv, process->mem);
    if (!emuenv.kernel.notify_process_termination_callbacks(process->mem)) {
        LOG_ERROR("{}: Could not notify process termination callbacks while destroying app {}", export_name, log_hex(app_id));
        return fail_stopped_process(SCE_KERNEL_ERROR_ERROR);
    }

    if (process->main_module_id > 0) {
        std::vector<SceUID> preload_ids;
        {
            const auto modules = emuenv.kernel.get_process_start_modules(process->mem, process->main_module_id);
            if (!modules) {
                LOG_ERROR("{}: Cannot enumerate modules while destroying app {}", export_name, log_hex(app_id));
                return fail_stopped_process(SCE_KERNEL_ERROR_ERROR);
            }
            for (const auto &module : modules->preloaded)
                preload_ids.push_back(module->info.modid);
        }
        for (auto it = preload_ids.rbegin(); it != preload_ids.rend(); ++it) {
            const SceUID module_id = *it;
            if (unload_module(emuenv, process->mem, module_id) < 0) {
                LOG_ERROR("{}: Could not unload module {} while destroying app {}", export_name, module_id, log_hex(app_id));
                return fail_stopped_process(SCE_KERNEL_ERROR_ERROR);
            }
        }
        if (unload_module(emuenv, process->mem, process->main_module_id) < 0) {
            LOG_ERROR("{}: Could not unload the main module while destroying app {}", export_name, log_hex(app_id));
            return fail_stopped_process(SCE_KERNEL_ERROR_ERROR);
        }
        process->main_module_id = 0;
    }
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

AppMgrBudgetType appmgr_budget_type_for_launch(const std::optional<SceSelfEbootParam> &eboot_param, SceUInt32 budget_size) {
    if (eboot_param)
        return eboot_param->app_mem_size_kb == 0 ? AppMgrBudgetType::game : AppMgrBudgetType::mini;
    return budget_size == 0 ? AppMgrBudgetType::game : AppMgrBudgetType::mini;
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

int appmgr_queue_secondary_process_exit(EmuEnvState &emuenv, SceUID thread_id) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot queue secondary process exit without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }

    const auto &mem = thread->cpu->mem;
    const std::lock_guard activation_lock(processes->activation_mutex);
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
            return open_file(process->io, path, flags, emuenv.vita_fs_path, export_name);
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
    std::array<uint64_t, 16> near_black_luma_tiles{};
    uint64_t near_black_luma_pixels = 0;
    uint64_t non_transparent_pixels = 0;
    uint32_t min_luminance = 255;
    uint32_t max_luminance = 0;
    uint32_t min_alpha = 255;
    uint32_t max_alpha = 0;
    uint32_t center_pixel = 0;
    const uint64_t captured_pixel_count = uint64_t(request.width) * request.height;
    for (uint32_t y = 0; y < request.height; ++y) {
        const uint32_t source_y = static_cast<uint32_t>(uint64_t(y) * frame.image_size.y / request.height);
        for (uint32_t x = 0; x < request.width; ++x) {
            const uint32_t source_x = static_cast<uint32_t>(uint64_t(x) * frame.image_size.x / request.width);
            const size_t source_offset = (size_t(source_y) * frame.image_size.x + source_x) * sizeof(uint32_t);
            const auto *pixel = source.data() + source_offset;
            const uint32_t luminance = (77 * pixel[0] + 150 * pixel[1] + 29 * pixel[2] + 128) >> 8;
            min_luminance = std::min(min_luminance, luminance);
            max_luminance = std::max(max_luminance, luminance);
            min_alpha = std::min(min_alpha, static_cast<uint32_t>(pixel[3]));
            max_alpha = std::max(max_alpha, static_cast<uint32_t>(pixel[3]));
            if (luminance <= 24) {
                ++near_black_luma_pixels;
                const size_t tile_index = size_t(y * 4 / request.height) * 4 + x * 4 / request.width;
                ++near_black_luma_tiles[tile_index];
            }
            if (pixel[3])
                ++non_transparent_pixels;
            if (x == request.width / 2 && y == request.height / 2)
                std::memcpy(&center_pixel, pixel, sizeof(center_pixel));
            std::memcpy(row.data() + size_t(x) * sizeof(uint32_t), pixel, sizeof(uint32_t));
        }

        const uint64_t row_address = uint64_t(request.base.address()) + uint64_t(y) * destination_stride;
        if (!write_guest_memory_with_cache_invalidation(mem, static_cast<Address>(row_address), row.data(), destination_row_size)) {
            LOG_ERROR("{}: failed to write Shell framebuffer row {} for app {} at {}", export_name, y, log_hex(app_id), log_hex(row_address));
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
        }
    }
    uint32_t destination_center_pixel = 0;
    const Address destination_center = static_cast<Address>(uint64_t(request.base.address())
        + uint64_t(request.height / 2) * destination_stride + uint64_t(request.width / 2) * sizeof(uint32_t));
    if (!read_guest_memory(mem, destination_center, &destination_center_pixel, sizeof(destination_center_pixel))) {
        LOG_ERROR("{}: failed to read back Shell framebuffer center for app {} at {}", export_name,
            log_hex(app_id), log_hex(destination_center));
    }

    LOG_DEBUG("{}: captured frame near-black pixels (luma <= 24) by 4x4 tiles for app {} (top to bottom): [{} {} {} {}] [{} {} {} {}] [{} {} {} {}] [{} {} {} {}]",
        export_name, log_hex(app_id),
        near_black_luma_tiles[0], near_black_luma_tiles[1], near_black_luma_tiles[2], near_black_luma_tiles[3],
        near_black_luma_tiles[4], near_black_luma_tiles[5], near_black_luma_tiles[6], near_black_luma_tiles[7],
        near_black_luma_tiles[8], near_black_luma_tiles[9], near_black_luma_tiles[10], near_black_luma_tiles[11],
        near_black_luma_tiles[12], near_black_luma_tiles[13], near_black_luma_tiles[14], near_black_luma_tiles[15]);
    LOG_DEBUG("{}: captured frame pixel check for app {}: near-black luma={}/{}, luma range={}..{}, alpha nonzero={}/{}, alpha range={}..{}, center raw={}",
        export_name, log_hex(app_id), near_black_luma_pixels, captured_pixel_count, min_luminance, max_luminance,
        non_transparent_pixels, captured_pixel_count, min_alpha, max_alpha, log_hex(center_pixel));
    LOG_DEBUG("{}: Shell framebuffer read-back center for app {}: {} (source center {})", export_name,
        log_hex(app_id), log_hex(destination_center_pixel), log_hex(center_pixel));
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
    AppMgrBudgetType budget_type, const AppMgrLaunchOption *option) {
    AppMgrLaunchStatus status{};
    status.launch_source_process_id = source_pid;
    status.launch_source_app_id = 0x1002;
    std::copy_n(name.begin(), std::min(name.size(), sizeof(status.app_name)), status.app_name);
    status.app_id = app_id;
    status.process_id = pid;
    status.budget_type = static_cast<SceUInt8>(budget_type);
    status.launch_argument_marker = option ? option->launch_argument_marker : 1;
    if (option) {
        status.infobar = option->infobar;
        status.launch_origin = option->launch_origin == 1 ? 1 : 0;
        std::copy_n(option->proxy_app_name, sizeof(status.bgm_proxy_app_name), status.bgm_proxy_app_name);
    }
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

bool appmgr_launch_option_supported(const AppMgrLaunchOption &option, bool allow_flags) {
    return (allow_flags || !option.flags) && !option.param_result && !option.use_common_dialog
        && option.enlarge_game_memory_size <= 109;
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

int appmgr_app_data_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<char> mount_point,
    const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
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
    default:
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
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
    write_mount_point(mem, mount_point, mounted_path);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    LOG_INFO("Mounted app data type {} at '{}' for process {}", log_hex(mount_id), mounted_path, pid.value_or(0));
    return 0;
}

int appmgr_app_data_mount_by_id(EmuEnvState &emuenv, int mount_id, Ptr<const char> id, Ptr<char> mount_point, const char *export_name) {
    if (mount_id != 0x6e) {
        LOG_WARN("Unsupported AppDataMountById type {}", log_hex(mount_id));
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    std::string title_id;
    if (!read_mount_string(emuenv.mem, id, 32, title_id) || title_id.empty() || !valid_mount_output(emuenv.mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (title_id == "new") {
        LOG_WARN("Writable appmeta promotion is not implemented");
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    std::string mounted_path;
    if (!vfs::mount_readonly_appmeta(emuenv.io, emuenv.vita_fs_path, title_id, mounted_path)) {
        LOG_WARN("Cannot mount appmeta for '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (mounted_path.size() >= 16 || !valid_mount_sfo(emuenv, emuenv.io, mounted_path, "/param.sfo", title_id, export_name)) {
        LOG_WARN("Invalid or encrypted appmeta SFO for '{}'", title_id);
        if (!vfs::unmount_appmeta(emuenv.io, mounted_path))
            LOG_ERROR("Failed to release rejected appmeta mount '{}'", mounted_path);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    write_mount_point(emuenv.mem, mount_point, mounted_path);
    LOG_INFO("Mounted appmeta with readable SFO for '{}' at '{}'", title_id, mounted_path);
    return 0;
}

int appmgr_check_rif(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<void> info,
    const char *export_name) {
    constexpr size_t info_size = 0x70;
    if (!path || !info)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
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
        LOG_INFO("CheckRifGD returned {} for an empty path; license info remains zeroed", log_hex(result));
        return result;
    }
    LOG_DEBUG("CheckRifGD accepted path '{}' with zeroed info; RIF parsing is not emulated", app_path);
    return 0;
}

int appmgr_game_data_mount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> source, Ptr<const char> patch,
    Ptr<const void> license, Ptr<char> mount_point, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, "GameDataMount");
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    std::string source_path;
    std::string patch_path;
    if (!read_mount_string(mem, source, 0x123, source_path) || !valid_mount_output(mem, mount_point)
        || (patch && !read_mount_string(mem, patch, 0x123, patch_path)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (license) {
        LOG_WARN("GameDataMount with an explicit license is not implemented");
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    if (source_path.starts_with("ux0:/") || source_path.starts_with("pd0:/"))
        source_path.erase(4, 1);
    if (patch_path.starts_with("ux0:/"))
        patch_path.erase(4, 1);
    if (source_path.empty()) {
        LOG_WARN("GameDataMount source path is empty");
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
    }
    const bool user_app = source_path.starts_with("ux0:app/");
    const bool firmware_app = source_path.starts_with("pd0:app/");
    if ((!user_app && !firmware_app) || source_path.size() <= 8) {
        LOG_WARN("Unsupported GameDataMount source '{}'", source_path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    const auto title_id = source_path.substr(8);
    if (user_app && patch && patch_path != "ux0:patch/" + title_id) {
        LOG_WARN("Unsupported GameDataMount patch '{}'", patch_path);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    if (firmware_app && !patch_path.empty()) {
        LOG_WARN("GameDataMount does not support patches for firmware app '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    std::string mounted_path;
    const bool mounted = firmware_app
        ? vfs::mount_readonly_firmware_app_data(io, emuenv.vita_fs_path, title_id, mounted_path)
        : vfs::mount_readonly_game_data(io, emuenv.vita_fs_path, title_id, bool(patch), mounted_path);
    if (!mounted) {
        LOG_WARN("Cannot mount game data for '{}'", title_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    if (!valid_mount_sfo(emuenv, io, mounted_path, "/sce_sys/param.sfo", title_id, export_name)) {
        LOG_WARN("Invalid or encrypted game data SFO for '{}'", title_id);
        if (!vfs::unmount_game_data(io, mounted_path))
            LOG_ERROR("Failed to release rejected game data mount '{}'", mounted_path);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("Mounted game data for '{}' at '{}' in read-only mode", title_id, mounted_path);
    return 0;
}

int appmgr_drm_mount(EmuEnvState &emuenv, SceUID thread_id, const SceAppMgrDrmOpenParam *param, bool mount,
    const char *export_name) {
    if (!param || param->size != sizeof(*param)
        || !std::memchr(param->dir_name, '\0', sizeof(param->dir_name))
        || !std::memchr(param->mount_point, '\0', sizeof(param->mount_point)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const auto context = get_process_io_context(emuenv, thread_id, mount ? "DrmOpen" : "DrmClose");
    if (!context)
        return RET_ERROR(context.error());
    return mount ? vfs::mount_addcont(*context->io, emuenv.vita_fs_path, param->mount_point, param->dir_name)
                 : vfs::unmount_addcont(*context->io, param->mount_point, param->dir_name);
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
        || content_id.empty() || content_id == "." || content_id == ".." || content_id.find_first_of("\\/:") != std::string::npos)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    std::string theme_directory_id = content_id;
    if (theme_path_ptr) {
        std::string theme_path;
        if (!read_mount_string(mem, theme_path_ptr, 0x123, theme_path))
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
        if (theme_path.starts_with("ux0:/"))
            theme_path.erase(4, 1);
        constexpr std::string_view theme_prefix = "ux0:theme/";
        if (!theme_path.starts_with(theme_prefix)) {
            LOG_WARN("Unsupported ThemeDataMount theme path '{}' for '{}'", theme_path, content_id);
            return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
        }
        theme_directory_id = theme_path.substr(theme_prefix.size());
        if (theme_directory_id.empty() || theme_directory_id.find_first_of("\\/:") != std::string::npos
            || theme_directory_id == "." || theme_directory_id == "..")
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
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
    const auto theme_root = emuenv.vita_fs_path / "ux0" / "theme";
    auto directory = theme_root / fs_utils::utf8_to_path(theme_directory_id);
    if (!theme_path_ptr) {
        directory = *resolved_directory;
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
    if (!vfs::mount_theme_data(io, directory, mounted_path, is_protected, license_file)) {
        LOG_WARN("Cannot mount theme data for '{}'", content_id);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    }
    write_mount_point(mem, mount_point, mounted_path);
    LOG_INFO("Mounted theme data for '{}' at '{}' ({})", content_id, mounted_path, export_name);
    return 0;
}

int appmgr_trophy_mount(EmuEnvState &emuenv, SceUID thread_id, int mount_id, SceUID process_id,
    Ptr<char> mount_point, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    LOG_INFO("TrophyMount called with mount_id {} and process_id {}", log_hex(mount_id), process_id);
    if (mount_id != 0x12C && mount_id != 0x12E)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    if (!valid_mount_output(mem, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    const bool source_mount = mount_id == 0x12C;
    std::string title_id;
    if (source_mount) {
        IOState *source_io = process_id == -2 || process_id == -3 ? &io : find_process_io_by_pid(emuenv, process_id);
        if (!source_io)
            return RET_ERROR(SCE_APPMGR_ERROR_PROCESS_NOT_FOUND);
        title_id = source_io->title_id;
    }
    if (source_mount && (title_id.empty() || title_id.find_first_of("\\/:") != std::string::npos || title_id == "." || title_id == ".."))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    const std::string mount_path = source_mount ? "app/" + title_id : "user/" + io.user_id + "/trophy/data/sce_trop";
    const fs::path host_path = emuenv.vita_fs_path / (source_mount ? "ux0" : "ur0") / fs_utils::utf8_to_path(mount_path);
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
        const auto license_root = emuenv.vita_fs_path / "ux0" / "license";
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
            emuenv.vita_fs_path / "ux0" / "patch", app_license_root);
    } else {
        mount_result = vfs::mount_trophy_data(io, host_path, mounted_device);
    }
    if (mount_result != 0)
        return RET_ERROR(mount_result);
    io.device_paths.trophy_relative_mount = mounted_device;
    write_mount_point(mem, mount_point, mounted_device);
    LOG_INFO("Mounted trophy {} directory at '{}'", source_mount ? "source" : "system", mounted_device);
    return 0;
}

int appmgr_trophy_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> title_id,
    Ptr<char> mount_point, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    std::string comm_id;
    LOG_INFO("TrophyMountById called with mount_id {}", log_hex(mount_id));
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
    LOG_INFO("Mounted trophy {} directory for '{}' at '{}'", title_data_mount ? "data" : "backup", comm_id, mounted_device);
    return 0;
}

int appmgr_umount(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> mount_point_ptr, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    std::string mount_point;
    if (!read_mount_string(mem, mount_point_ptr, 15, mount_point))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER);
    LOG_INFO("Unmounting AppMgr mount '{}'", mount_point);
    if (vfs::unmount_game_data(io, mount_point) || vfs::unmount_appmeta(io, mount_point)
        || vfs::unmount_app_data(io, mount_point) || vfs::unmount_theme_data(io, mount_point))
        return 0;
    if (vfs::unmount_trophy_data(io, mount_point)) {
        if (io.device_paths.trophy_relative_mount == mount_point)
            io.device_paths.trophy_relative_mount.clear();
        return 0;
    }
    if (mount_point == "ux0:picture" || mount_point == "friend0:" || mount_point == "psnmsg0:"
        || mount_point == "near0:" || mount_point == "ux0:music" || mount_point == "ux0:calendar"
        || mount_point == "ux0:video" || mount_point == "sqlite0:/" || mount_point == "attach0:/"
        || mount_point == "ux0:pspemu/" || mount_point == "checkout0:/" || mount_point == "webbrowser0:/"
        || mount_point == "ux0:mms/photo" || mount_point == "ux0:mms/music" || mount_point == "ux0:mms/video")
        return 0;
    LOG_WARN("Unknown or unsupported AppMgr mount '{}'", mount_point);
    return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
}

int appmgr_work_dir_mount_by_id(EmuEnvState &emuenv, SceUID thread_id, int mount_id, Ptr<const char> id,
    Ptr<char> mount_point, const char *export_name) {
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
    if (result != 0)
        return RET_ERROR(result);
    if (mounted_path.size() >= 16) {
        if (!vfs::unmount_app_data(io, mounted_path))
            LOG_ERROR("Cannot roll back oversized work directory mount '{}'", mounted_path);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    write_mount_point(mem, mount_point, mounted_path);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    LOG_INFO("Mounted work directory type {} for '{}' at '{}' in process {}", log_hex(mount_id), id_string, mounted_path, pid.value_or(0));
    return 0;
}

SceInt32 appmgr_safe_memory(EmuEnvState &emuenv, SceUID thread_id, void *buffer, SceSize size, SceOff offset,
    const char *export_name, bool save) {
    if (!buffer)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    if (offset < 0 || static_cast<uint64_t>(offset) + size > SCE_APPUTIL_SAFEMEMORY_MEMORY_SIZE)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    const auto context = get_process_io_context(emuenv, thread_id, save ? "SaveSafeMemory" : "LoadSafeMemory");
    if (!context)
        return RET_ERROR(context.error());
    const auto result = execute_savedata_safe_memory(emuenv, *context->io, buffer, size, offset, export_name, save);
    if (result < 0)
        return RET_ERROR(result);
    return save || result > 0 ? static_cast<SceInt32>(size) : 0;
}

int appmgr_get_app_state(EmuEnvState &emuenv, SceUID thread_id, SceAppMgrAppState *app_state, SceUInt32 size,
    const char *export_name) {
    if (!app_state)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    constexpr size_t minimum_size = offsetof(SceAppMgrAppState, appEventNum) + sizeof(SceAppMgrAppState::appEventNum);
    if (size < minimum_size)
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_PARAMETER2);
    const auto *events = get_process_appmgr_events(emuenv, thread_id);
    if (!events)
        return RET_ERROR(SCE_APPMGR_ERROR_STATE);
    std::memset(app_state, 0, std::min<size_t>(size, sizeof(*app_state)));
    app_state->appEventNum = events->pending_count();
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
        export_name, load_exec.launch_mode, false, false, &load_exec);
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
    if (identity->is_shell())
        return 3;
    bool mini_budget = identity->self_eboot_param && identity->self_eboot_param->app_mem_size_kb != 0;
    if (!mini_budget) {
        if (auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>()) {
            const std::lock_guard lock(processes->mutex);
            mini_budget = std::ranges::any_of(processes->processes, [&](const auto &process) {
                return process->pid == identity->pid
                    && process->launch_status.budget_type == static_cast<SceUInt8>(AppMgrBudgetType::mini);
            });
        }
    }
    if (!mini_budget)
        return std::unexpected(static_cast<SceInt32>(SCE_APPMGR_ERROR_SHELL_ONLY));
    return identity->pid;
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
        if ((*it)->state != SecondaryProcess::State::created)
            return RET_ERROR(SCE_APPMGR_ERROR_STATE);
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
    const SceUID fd = open_file(io, path.c_str(), SCE_O_RDONLY, emuenv.vita_fs_path, export_name);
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
        if (launch_option->physical_contiguous_size)
            LOG_WARN("LaunchAppByName2ndStage ignores requested physical contiguous memory {} for '{}' because it is not emulated",
                log_hex(launch_option->physical_contiguous_size), self_path);
    }

    auto *processes = emuenv.kernel.obj_store.get<AppMgrProcesses>();
    if (!processes) {
        LOG_ERROR("Cannot complete a Shell launch without AppMgr process state");
        return static_cast<int>(SCE_KERNEL_ERROR_ERROR);
    }
    if (const auto pending_uri = find_pending_uri_launch_by_id(emuenv, app_id)) {
        const auto eboot_separator = self_path.rfind('/');
        const auto title_separator = eboot_separator == std::string::npos || eboot_separator == 0
            ? std::string::npos
            : self_path.rfind('/', eboot_separator - 1);
        if (eboot_separator == std::string::npos || title_separator == std::string::npos
            || self_path.substr(eboot_separator + 1) != "eboot.bin") {
            LOG_ERROR("LaunchAppByName2ndStage cannot derive a title ID from URI target path '{}'", self_path);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_SELF_PATH);
        }
        const std::string title_id = self_path.substr(title_separator + 1, eboot_separator - title_separator - 1);
        if (title_id.empty() || title_id.size() > 31
            || !std::ranges::all_of(title_id, [](unsigned char ch) {
                   return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
               })) {
            LOG_ERROR("LaunchAppByName2ndStage received invalid URI target title ID '{}'", title_id);
            return RET_ERROR(SCE_APPMGR_ERROR_INVALID_APP_PATH);
        }

        auto title_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(title_id.size() + 1), "AppMgr_uri_title_id");
        auto param_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(pending_uri->uri.size() + 1), "AppMgr_uri_launch_param");
        if (!title_buffer || !param_buffer)
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        if (!write_guest_memory(thread->cpu->mem, title_buffer.get(), title_id.c_str(), static_cast<uint32_t>(title_id.size() + 1))
            || !write_guest_memory(thread->cpu->mem, param_buffer.get(), pending_uri->uri.c_str(),
                static_cast<uint32_t>(pending_uri->uri.size() + 1)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

        bool already_loaded = false;
        {
            const std::lock_guard lock(processes->mutex);
            already_loaded = std::ranges::any_of(processes->processes, [&title_id](const auto &process) {
                return process->title_id == title_id;
            });
        }
        SecondaryProcessLoadExec uri_launch{};
        uri_launch.app_id = pending_uri->app_id;
        uri_launch.initial_app_id = pending_uri->app_id;
        uri_launch.ux0_app = appmgr_is_basic_app_launch(self_path, "ux0", title_id);
        uri_launch.pd0_app = appmgr_is_basic_app_launch(self_path, "pd0", title_id);
        uri_launch.firmware_app = self_path.starts_with("vs0:") || uri_launch.pd0_app;
        uri_launch.redirect_stdio = emuenv.io.redirect_stdio;
        uri_launch.user_id = emuenv.io.user_id;
        uri_launch.process_attr = process_attr;
        uri_launch.launch_mode = pending_uri->status.launch_mode;
        uri_launch.app_path = self_path.substr(0, eboot_separator);
        uri_launch.relative_self_path = self_path.substr(eboot_separator + 1);
        uri_launch.title_id = title_id;
        uri_launch.user_name = emuenv.io.user_name;
        uri_launch.launch_param = pending_uri->uri;
        uri_launch.arguments.push_back(pending_uri->uri);
        uri_launch.launch_status = pending_uri->status;
        std::copy_n(title_id.begin(), std::min(title_id.size(), sizeof(uri_launch.launch_status.app_name)),
            uri_launch.launch_status.app_name);
        const int materialize_result = appmgr_launch_app_by_path(emuenv, thread_id, path,
            title_buffer.get_ptr<const char>(), budget_size, param_buffer.get_ptr<const char>(), process_attr,
            option, "LaunchAppByName2ndStage", pending_uri->status.launch_mode, already_loaded, true,
            already_loaded ? nullptr : &uri_launch, true);
        if (materialize_result < 0)
            return RET_ERROR(materialize_result);
        {
            const std::lock_guard lock(processes->mutex);
            std::erase_if(processes->pending_uri_launches, [app_id](const auto &launch) { return launch.app_id == app_id; });
        }
        if (already_loaded) {
            LOG_INFO("LaunchAppByName2ndStage delivered URI '{}' to existing app '{}'", pending_uri->uri, title_id);
            return materialize_result;
        }
    }
    const std::lock_guard launch_lock(processes->launch_mutex);
    bool needs_activation = false;
    SceUID process_id = 0;
    std::optional<SceSelfEbootParam> eboot_param;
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
        eboot_param = (*it)->self_eboot_param;
    }

    const AppMgrBudgetType budget_type = appmgr_budget_type_for_launch(eboot_param, budget_size);
    if (!needs_activation) {
        const SceUInt32 enlarge_game_memory_size = launch_option ? launch_option->enlarge_game_memory_size : 0;
        const int budget_result = appmgr_arbitrate_launch_budget(emuenv, thread_id, app_id,
            budget_type, process_attr, enlarge_game_memory_size, "LaunchAppByName2ndStage");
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
            const size_t required_events = 1 + ((process_attr & 1) != 0);
            if (processes->shell_events.size() + processes->reserved_shell_events > 180 - required_events) {
                LOG_ERROR("LaunchAppByName2ndStage has no free Shell event slot");
                return static_cast<int>(SCE_APPMGR_ERROR_BUSY);
            }
            const auto previous_launch_status = (*it)->launch_status;
            (*it)->app_id = started_app_id;
            (*it)->launch_status.app_id = started_app_id;
            (*it)->launch_status.budget_type = static_cast<SceUInt8>(budget_type);
            (*it)->launch_status.process_attr = process_attr;
            if (launch_option) {
                (*it)->launch_status.infobar = launch_option->infobar;
                (*it)->launch_status.launch_argument_marker = launch_option->launch_argument_marker;
                (*it)->launch_status.launch_origin = launch_option->launch_origin == 1 ? 1 : 0;
                std::copy_n(launch_option->proxy_app_name, sizeof((*it)->launch_status.bgm_proxy_app_name),
                    (*it)->launch_status.bgm_proxy_app_name);
            }
            const auto status = make_secondary_app_status(**it);
            if (launch_option && launch_option->status
                && !write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status.status)) {
                (*it)->app_id = app_id;
                (*it)->launch_status = previous_launch_status;
                LOG_ERROR("LaunchAppByName2ndStage received an invalid status output at {}", log_hex(launch_option->status.address()));
                return static_cast<int>(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            }
            SceAppMgrShellEvent loaded_event{};
            loaded_event.event = 2;
            loaded_event.data.loaded.process_id = (*it)->pid;
            loaded_event.data.loaded.app_id = started_app_id;
            appmgr_queue_shell_event(*processes, loaded_event);
            if (process_attr & 1)
                ++processes->reserved_shell_events;
        }
    }

    if (needs_activation) {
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
    } else if (process_attr & 1) {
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
        for (const auto &module : modules->preloaded) {
            const auto lease = emuenv.kernel.acquire_module_start(process.mem, module);
            if (!lease) {
                LOG_ERROR("Preloaded module {} disappeared from process {}", module->info.modid, process.pid);
                return SCE_KERNEL_ERROR_ERROR;
            }
            const auto result = start_module(emuenv, *module);
            if (result != SCE_KERNEL_START_SUCCESS) {
                LOG_ERROR("Preloaded module {} failed to start in process {}: {}", module->info.module_name, process.pid, log_hex(result));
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
    return emuenv.kernel.start_process_main_thread(main_thread, process.arguments);
}

int appmgr_destroy_app_by_app_id(EmuEnvState &emuenv, SceUID thread_id, SceInt32 app_id,
    bool pending_only, const char *export_name, SceInt32 exit_reason, bool relaunch_pending) {
    return appmgr_destroy_secondary_process(emuenv, thread_id, app_id, pending_only, export_name, exit_reason,
        relaunch_pending, gxm::terminate_secondary_process_gxm, unload_module);
}

static int appmgr_launch_app_by_path_internal(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path,
    Ptr<const char> title_id, SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr,
    Ptr<const void> option, const char *export_name, SceUInt32 launch_mode, bool queue_launch_by_name_event,
    bool allow_firmware_caller, SecondaryProcessLoadExec *relaunch, bool allow_option_flags) {
    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("{}: unknown thread {}", export_name, thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    LOG_INFO("{} appmgr_launch_app_by_path arguments: thread_id={}, path='{}', title_id='{}', budget_size={}, "
             "param='{}', process_attr={}, option={}, launch_mode={}, queue_launch_by_name_event={}, "
             "allow_firmware_caller={}, relaunch={}, allow_option_flags={}",
        export_name, thread_id, appmgr_mount_log_string(thread->cpu->mem, path, 292),
        appmgr_mount_log_string(thread->cpu->mem, title_id, 32), log_hex(budget_size),
        appmgr_mount_log_string(thread->cpu->mem, param, 1023), log_hex(process_attr), log_hex(option.address()),
        log_hex(launch_mode), queue_launch_by_name_event, allow_firmware_caller, relaunch != nullptr, allow_option_flags);
    const auto caller = emuenv.kernel.get_process_identity(thread->cpu->mem);
    if (!caller || (!caller->is_shell() && !(allow_firmware_caller && caller->is_firmware_app()))) {
        LOG_ERROR("{} caller is not allowed to launch apps", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID);
    }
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
    const AppMgrBudgetType requested_budget_type = appmgr_budget_type_for_launch(std::nullopt, budget_size);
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
    if (budget_size != 0)
        LOG_WARN("{} records the process budget class but does not emulate its memory allocation: {}",
            export_name, log_hex(budget_size));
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
        if (launch_option->physical_contiguous_size)
            LOG_WARN("{} ignores requested physical contiguous memory {} for '{}' because it is not emulated",
                export_name, log_hex(launch_option->physical_contiguous_size), name);
        if (launch_option->launch_argument_marker || launch_option->launch_origin)
            LOG_WARN("{} argument marker and launch origin are not yet emulated", export_name);
    }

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
            } catch (const std::bad_alloc &) {
                LOG_ERROR("{} could not update pending arguments for '{}'", export_name, name);
                return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
            }
            existing->launch_param = std::move(launch_param);
            existing->arguments = std::move(arguments);
            LOG_INFO("{} updated pending launch for '{}' on process {}", export_name, name, existing->pid);
            return existing->pid;
        }

        if (existing->state != SecondaryProcess::State::started || !queue_launch_by_name_event) {
            LOG_ERROR("{} cannot relaunch '{}' while process {} is in state {}",
                export_name, name, existing->pid, static_cast<unsigned>(existing->state));
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }
        if (processes.shell_events.size() + processes.reserved_shell_events >= 180) {
            LOG_ERROR("{} has no free Shell event slot for relaunching '{}'", export_name, name);
            return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
        }

        SceAppMgrShellEvent launch_event{};
        launch_event.event = 6;
        launch_event.data.launch_by_name.app_ids[0] = existing->app_id;
        launch_event.data.launch_by_name.app_ids[1] = existing->app_id;
        try {
            existing->pending_launch_params.push_back(std::move(launch_param));
            try {
                appmgr_queue_shell_event(processes, launch_event);
            } catch (const std::bad_alloc &) {
                existing->pending_launch_params.pop_back();
                throw;
            }
        } catch (const std::bad_alloc &) {
            LOG_ERROR("{} could not queue relaunch for '{}'", export_name, name);
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
        existing->events.queue_launch_param();
        LOG_INFO("{} queued relaunch for '{}' on process {} with parameter '{}'", export_name, name,
            existing->pid, existing->pending_launch_params.back());
        return existing->pid;
    }

    if (!queue_launch_by_name_event && !relaunch) {
        process_lock.unlock();
        const int budget_result = appmgr_arbitrate_launch_budget(emuenv, thread_id, 0,
            requested_budget_type, process_attr, launch_option ? launch_option->enlarge_game_memory_size : 0,
            export_name);
        if (budget_result < 0)
            return RET_ERROR(budget_result);
        process_lock.lock();
    }

    const char *diagnostic = std::getenv("VITA3K_EXPERIMENTAL_START_SECONDARY");
    const bool diagnostic_start = !relaunch && diagnostic && std::strcmp(diagnostic, "1") == 0;
    const size_t required_shell_events = (queue_launch_by_name_event && diagnostic_start ? 2 : 1)
        + (diagnostic_start || (process_attr & 1) ? 1 : 0);
    const size_t consumed_uri_slots = relaunch
        ? static_cast<size_t>(std::ranges::count_if(processes.pending_uri_launches, [relaunch](const auto &launch) {
              return launch.app_id == relaunch->app_id;
          }))
        : 0;
    const size_t reserved_app_count = processes.processes.size() + processes.pending_uri_launches.size() - consumed_uri_slots;
    if (reserved_app_count >= 19
        || processes.shell_events.size() + processes.reserved_shell_events + required_shell_events > 180) {
        LOG_ERROR("{} has no free application slot or Shell event slot", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
    }

    auto process = std::make_unique<SecondaryProcess>();
    process->path = self_path;
    process->title_id = name;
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
    if (ux0_app && !vfs::mount_application_game_data(process->io, emuenv.vita_fs_path)) {
        LOG_ERROR("{} could not mount game data for '{}'", export_name, name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const std::string sfo_path = ux0_app ? "app0:sce_sys/param.sfo" : process->io.app_path + "/sce_sys/param.sfo";
    vfs::FileBuffer sfo_buffer;
    SfoFile process_sfo{};
    if (read_file_to_buffer(process->io, sfo_path.c_str(), emuenv.vita_fs_path, sfo_buffer, export_name)
        && sfo::load(process_sfo, sfo_buffer)) {
        process->sfo = std::move(process_sfo);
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
                    [&emuenv] { return app::get_savedata_open_psid(emuenv.vita_fs_path); })) {
                LOG_ERROR("{} could not mount savedata for '{}'", export_name, name);
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
            process->apputil.io = &process->io;
        }
    }
    std::array<uint8_t, 16> license_key{};
    if (ux0_app && name.starts_with("PCS")) {
        std::string content_id;
        if (sfo::get_data_by_key(content_id, *process->sfo, "CONTENT_ID")
            && content_id.size() == 36
            && std::ranges::all_of(content_id, [](unsigned char ch) {
                   return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
               })) {
            SceNpDrmLicense license{};
            const auto license_directory = emuenv.vita_fs_path / "ux0" / "license" / "app" / name;
            const auto license_path = find_license_for_content_id(license_directory, content_id);
            if (license_path && open_license(*license_path, license))
                std::copy(std::begin(license.key), std::end(license.key), license_key.begin());
            else
                LOG_WARN("{} could not read the license for '{}'; using the default SELF key", export_name, name);
        } else {
            LOG_WARN("{} has no valid content ID for '{}'; using the default SELF key", export_name, name);
        }
    }
    if (!init(process->mem, true)) {
        LOG_ERROR("{} could not initialize memory for '{}'", export_name, name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }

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
        std::vector<SceUID> preload_ids;
        if (process->main_module_id > 0) {
            const auto modules = emuenv.kernel.get_process_start_modules(process->mem, process->main_module_id);
            if (modules) {
                for (const auto &module : modules->preloaded)
                    preload_ids.push_back(module->info.modid);
            }
        }
        for (auto it = preload_ids.rbegin(); it != preload_ids.rend(); ++it) {
            if (unload_module(emuenv, process->mem, *it) < 0) {
                LOG_ERROR("{} could not unload preloaded module {}; retaining process '{}' until session shutdown", export_name, *it, name);
                processes.processes.push_back(std::move(process));
                return;
            }
        }
        if (process->main_module_id > 0 && unload_module(emuenv, process->mem, process->main_module_id) < 0) {
            LOG_ERROR("{} could not unload failed process '{}'; retaining its memory until session shutdown", export_name, name);
            processes.processes.push_back(std::move(process));
            return;
        }
        if (!emuenv.kernel.release_thread_address_space(process->mem)) {
            LOG_ERROR("{} could not release failed process '{}'; retaining its memory until session shutdown", export_name, name);
            processes.processes.push_back(std::move(process));
        }
    };

    if (!emuenv.kernel.register_process_identity(process->mem, {
                                                                   .app_path = process->io.app_path,
                                                                   .self_name = fs_utils::path_to_utf8(fs::path(ux0_app ? "eboot.bin" : self_path).filename()),
                                                               })
        || !init_exported_vars(emuenv, process->mem)) {
        LOG_ERROR("{} could not initialize process '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    const std::string module_path = ux0_app
        ? (relaunch ? "app0:/" + relaunch->relative_self_path : "app0:eboot.bin")
        : self_path;
    process->main_module_id = load_module(emuenv, process->mem, process->io,
        module_path, ux0_app ? license_key.data() : nullptr);
    if (process->main_module_id < 0) {
        const int error = process->main_module_id;
        LOG_ERROR("{} could not load '{}'", export_name, self_path);
        cleanup();
        return RET_ERROR(error);
    }
    if (!preload_process_modules(emuenv, process->mem, process->io, ux0_app ? license_key.data() : nullptr)) {
        LOG_ERROR("{} could not preload modules for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const auto module = emuenv.kernel.find_module(process->mem, process->main_module_id);
    const auto identity = emuenv.kernel.get_process_identity(process->mem);
    if (!module || !identity || !module->info.start_entry) {
        LOG_ERROR("{} could not prepare the main module for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    process->self_eboot_param = identity->self_eboot_param;
    const AppMgrBudgetType budget_type = appmgr_budget_type_for_launch(process->self_eboot_param, budget_size);
    if (process->self_eboot_param && budget_type != requested_budget_type) {
        LOG_WARN("{} budget size {} disagrees with SELF app memory size {} KiB for '{}'",
            export_name, log_hex(budget_size), process->self_eboot_param->app_mem_size_kb, name);
    }
    auto main_thread = emuenv.kernel.create_process_main_thread(process->mem, name.c_str(), module->info.start_entry);
    if (!main_thread) {
        LOG_ERROR("{} could not create the main thread for '{}'", export_name, name);
        cleanup();
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    process->pid = identity->pid;
    process->main_thread_id = main_thread->id;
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
                                      : make_appmgr_launch_status(name, caller->pid, pid, app_id, budget_type,
                                            launch_option ? &*launch_option : nullptr);
    process->launch_status.app_id = app_id;
    process->launch_status.process_id = pid;
    process->launch_status.activated = relaunch && relaunch->activated;
    process->launch_status.process_attr = process_attr;
    process->launch_status.launch_mode = launch_mode;
    if (diagnostic_start)
        process->state = SecondaryProcess::State::starting;
    else
        LOG_INFO("{} created process {} for '{}' as app {} (budget type {}); waiting for Shell activation",
            export_name, log_hex(pid), name, log_hex(app_id), static_cast<unsigned>(budget_type));
    if (launch_option && launch_option->status) {
        const auto status = make_secondary_app_status(*process);
        if (!write_appmgr_launch_status(thread->cpu->mem, launch_option->status, status.status)) {
            LOG_ERROR("{} received an invalid status output at {}", export_name, log_hex(launch_option->status.address()));
            process->app_id = 0;
            main_thread.reset();
            cleanup();
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
    }
    auto *registered_process = process.get();
    processes.processes.push_back(std::move(process));
    if (diagnostic_start) {
        ++processes.reserved_shell_events;
        process_lock.unlock();
        const SceInt32 result = appmgr_start_secondary_process(emuenv, *registered_process);
        process_lock.lock();
        --processes.reserved_shell_events;
        if (result < 0) {
            registered_process->state = SecondaryProcess::State::start_failed;
            registered_process->app_id = 0;
            LOG_ERROR("{} could not start secondary process {}: {}", export_name, pid, log_hex(result));
            process_lock.unlock();
            ThreadHostWait host_wait(thread);
            emuenv.kernel.stop_threads_in_address_space(registered_process->mem);
            return RET_ERROR(result);
        }
        registered_process->state = SecondaryProcess::State::started;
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
    } else if (process_attr & 1) {
        ++processes.reserved_shell_events;
        process_lock.unlock();
        appmgr_start_background_app(emuenv, thread_id, app_id, true, export_name);
    }
    return pid;
}

int appmgr_launch_app_by_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<const char> title_id,
    SceUInt32 budget_size, Ptr<const char> param, SceUInt32 process_attr, Ptr<const void> option,
    const char *export_name, SceUInt32 launch_mode, bool queue_launch_by_name_event, bool allow_firmware_caller,
    SecondaryProcessLoadExec *relaunch, bool allow_option_flags) {
    return appmgr_launch_app_by_path_internal(emuenv, thread_id, path, title_id, budget_size, param, process_attr,
        option, export_name, launch_mode, queue_launch_by_name_event, allow_firmware_caller, relaunch, allow_option_flags);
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

    const std::string self_path = "vs0:app/" + app_name + "/eboot.bin";
    auto path_buffer = alloc_block(thread->cpu->mem, static_cast<uint32_t>(self_path.size() + 1), "AppMgr_launch_path");
    if (!path_buffer) {
        LOG_ERROR("LaunchAppByNameForShell could not allocate a path buffer for '{}'", app_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (!write_guest_memory(thread->cpu->mem, path_buffer.get(), self_path.c_str(), static_cast<uint32_t>(self_path.size() + 1))) {
        LOG_ERROR("LaunchAppByNameForShell could not write the path for '{}'", app_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    const int process_id = appmgr_launch_app_by_path(emuenv, thread_id, path_buffer.get_ptr<const char>(), name,
        0, param, 0, {}, export_name, static_cast<SceUInt32>(flags), true, false);
    if (process_id < 0)
        return RET_ERROR(process_id);

    const auto app = find_secondary_app_by_name(emuenv, app_name);
    if (!app || app->status.process_id != process_id) {
        LOG_ERROR("LaunchAppByNameForShell created process {} for '{}' without an AppMgr status", process_id, app_name);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    LOG_DEBUG("LaunchAppByNameForShell created process {} for '{}' with app ID {}", process_id, app_name, app->status.app_id);
    return app->status.app_id;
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
    if (processes->processes.size() + processes->pending_uri_launches.size() >= 19
        || processes->shell_events.size() + processes->reserved_shell_events >= 180) {
        LOG_ERROR("{} has no free application slot or Shell event slot", export_name);
        return RET_ERROR(SCE_APPMGR_ERROR_BUSY);
    }
    PendingUriLaunch pending{};
    pending.uri = std::move(uri_value);
    pending.eviction_threshold_class = eviction_threshold_class;
    pending.resume_creator_on_launch_failure = resume_creator_on_launch_failure;
    const SceUID app_id = static_cast<SceUID>((processes->app_generation << 16)
        | (2 * (processes->processes.size() + processes->pending_uri_launches.size() + 1) + 2));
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
        processes->pending_uri_launches.push_back(std::move(pending));
        try {
            appmgr_queue_shell_event(*processes, launch_event);
        } catch (const std::bad_alloc &) {
            processes->pending_uri_launches.pop_back();
            throw;
        }
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{} could not reserve Shell state for URI launch", export_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    processes->app_generation = (processes->app_generation + 1) & 0x7fff;
    LOG_INFO("{} queued URI '{}' for Shell/LSDB resolution as app {} with launch mode {}",
        export_name, processes->pending_uri_launches.back().uri, log_hex(app_id), log_hex(launch_mode | 0x100000));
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
        launch_callback_owner->notify_callback(*launch_callback, 1);
    if (param_callback)
        param_callback_owner->notify_callback(*param_callback, 0);
    return result;
}

int appmgr_queue_shell_notification(EmuEnvState &emuenv, const SceAppMgrNotificationRequest &request, SceInt32 wait,
    const char *export_name) {
    if (request.type != 0) {
        LOG_ERROR("{}: invalid Shell notification type {}", export_name, request.type);
        return static_cast<int>(SCE_APPMGR_ERROR_INVALID);
    }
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
    SceInt32 wait, const char *export_name) {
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
    return appmgr_queue_shell_notification(emuenv, request_copy, wait, export_name);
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
    status = {};
    std::copy_n(title_id.begin(), std::min(title_id.size(), sizeof(status.appName) - 1), status.appName);
    status.appId = 0;
    status.processId = process_id;
    status.activated = find_active_secondary_app(emuenv) ? 0 : 1;
    status.processRunRequested = 1;
    status.budgetType = static_cast<uint8_t>(is_shell ? AppMgrBudgetType::system : AppMgrBudgetType::game);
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
    } else if (const auto pending = find_pending_uri_launch_by_id(emuenv, id)) {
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
    if (const auto pending = find_pending_uri_launch_by_id(emuenv, id)) {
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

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

#include <emuenv/state.h>

#include <app/state.h>
#include <audio/state.h>
#include <camera/state.h>
#include <cheat/state.h>
#include <compat/state.h>
#include <config/state.h>
#include <cpu/state.h>
#include <ctrl/state.h>
#include <dialog/state.h>
#include <display/state.h>
#include <gxm/state.h>
#include <http/state.h>
#include <ime/state.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <motion/state.h>
#include <net/state.h>
#include <ngs/state.h>
#include <nids/types.h>
#include <np/state.h>
#include <overlay/display_manager.h>
#include <packages/license.h>
#include <packages/sfo.h>
#include <regmgr/state.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <touch/state.h>
#include <v3kn/activity.h>
#include <v3kn/state.h>
#include <v3kn/storage.h>

#include <gdbstub/state.h>

#include <util/log.h>
#include <util/warning.h>

GxmContextAccess::GxmContextAccess(EmuEnvState &emuenv, SceUID thread_id, Ptr<SceGxmContext> context, const char *export_name)
    : process_lock(emuenv.gxm.process_states_mutex, std::defer_lock) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !context) {
        LOG_ERROR("{}: invalid thread or GXM context", export_name);
        return;
    }
    MemState &mem = caller->cpu->mem;
    context_data = context.get(mem);
    if (!context_data) {
        LOG_ERROR("{}: invalid thread or GXM context", export_name);
        return;
    }
    if (emuenv.kernel.is_primary_address_space(mem)) {
        state = &emuenv.gxm;
        valid = true;
        return;
    }
    {
        ThreadHostWait host_wait(caller);
        process_lock.lock();
    }
    const auto process = emuenv.gxm.process_states.find(&mem);
    if (emuenv.gxm.process_states_shutdown || process == emuenv.gxm.process_states.end()) {
        LOG_ERROR("{}: secondary process has no GXM state", export_name);
        return;
    }
    state = process->second.get();
    if (!state->immediate_contexts.contains(context_data) && !state->deferred_contexts.contains(context_data)) {
        state = nullptr;
        LOG_ERROR("{}: invalid or unsupported secondary GXM context", export_name);
        return;
    }
    valid = true;
}

// initialize the unique_ptr then the reference each time
// this is VERY repetitive
DISABLE_WARNING_BEGIN(5038, "-Wreorder-ctor")
EmuEnvState::EmuEnvState()
    : _app_info(new sfo::SfoAppInfo)
    , app_info(*_app_info)
    , _cfg(new Config)
    , cfg(*_cfg)
    , _mem(new MemState)
    , mem(*_mem)
    , _ctrl(new CtrlState)
    , ctrl(*_ctrl)
    , _touch(new TouchState)
    , touch(*_touch)
    , _kernel(new KernelState)
    , kernel(*_kernel)
    , _audio(new AudioState)
    , audio(*_audio)
    , _app(new AppState)
    , app(*_app)
    , _gxm(new GxmState)
    , gxm(*_gxm)
    , _io(new IOState)
    , io(*_io)
    , _motion(new MotionState)
    , motion(*_motion)
    , _net(new NetState)
    , net(*_net)
    , _netctl(new NetCtlState)
    , netctl(*_netctl)
    , _ngs(new ngs::State)
    , ngs(*_ngs)
    , _np(new NpState)
    , np(*_np)
    , _display(new DisplayState)
    , display(*_display)
    , _common_dialog(new DialogState)
    , common_dialog(*_common_dialog)
    , _ime(new Ime)
    , ime(*_ime)
    , _license(new License)
    , license(*_license)
    , _regmgr(new RegMgrState)
    , regmgr(*_regmgr)
    , _v3kn(new V3KNState)
    , v3kn(*_v3kn)
    , _sfo_handle(new SfoFile)
    , sfo_handle(*_sfo_handle)
    , _gdb(new GDBState)
    , gdb(*_gdb)
    , _http(new HTTPState)
    , http(*_http)
    , _camera(new CameraState)
    , camera(*_camera)
    , _compat(new CompatState)
    , compat(*_compat)
    , _cheat(new CheatState)
    , cheat(*_cheat) {
    mem.trophy_unlock_callback = [this](const TrophyUnlockEvent &event) {
        v3kn::add_pending_trophy_sync(*this, event.npcomm_id);
        const auto source_process_id = io.device_paths.trophy_source_process_id;
        const auto &title_id = io.device_paths.trophy_source_title_id;
        const auto &title_name = io.device_paths.trophy_source_title_name;
        if (!source_process_id || title_id.empty() || title_name.empty()) {
            LOG_ERROR("LLE trophy unlock has no game metadata for source process {}",
                source_process_id ? std::to_string(*source_process_id) : "unknown");
            return;
        }

        v3kn::post_trophy_activity(*this, TrophyActivityPost{
                                              .title_id = title_id,
                                              .title_name = title_name,
                                              .npcomm_id = event.npcomm_id,
                                              .trophy_id = event.trophy_id,
                                              .grade = event.grade,
                                              .name = event.name,
                                              .hidden = event.hidden,
                                          });
    };
    set_np_activity_post_status_callback(mem, io);
}

void EmuEnvState::set_np_activity_post_status_callback(MemState &target_mem, const IOState &target_io) {
    target_mem.np_activity_post_status_callback = [this, &target_io](std::string_view message, std::optional<std::string_view> action_uri) {
        const auto result = v3kn::post_np_activity_status(*this, target_io, message, action_uri);
        if (result != v3kn::NpActivityPostStatusResult::valid && result != v3kn::NpActivityPostStatusResult::signed_out)
            LOG_WARN("[NpActivity LLE] Skipping V3KN post for invalid status (reason={})", static_cast<int>(result));
    };
}
DISABLE_WARNING_END;

// this is necessary to forward declare unique_ptrs (so that they can call the appropriate destructor)
EmuEnvState::~EmuEnvState() = default;

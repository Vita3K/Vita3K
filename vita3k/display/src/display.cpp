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

#include <display/functions.h>

#include <cheat/functions.h>
#include <config/state.h>
#include <ctrl/functions.h>
#include <dialog/state.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <kernel/state.h>
#include <renderer/state.h>

#include <algorithm>
#include <chrono>
#include <motion/functions.h>
#include <touch/functions.h>
#include <util/log.h>

// Code heavily influenced by PPSSSPP's SceDisplay.cpp

static constexpr int NATIVE_VBLANK_RATE = 60;
// The bit of the first display head in its vblank event
static constexpr SceUInt32 VBLANK_EVENT_BIT = 0x1;

static int current_vblank_rate(const DisplayState &display) {
    const int rate = display.vblank_rate.load();
    return std::clamp(rate > 0 ? rate : display.host_refresh_rate.load(), DisplayState::MIN_VBLANK_RATE, DisplayState::MAX_VBLANK_RATE);
}

static uint64_t steady_time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void vblank_sync_thread(EmuEnvState &emuenv) {
    DisplayState &display = emuenv.display;
    // what the game sees through sceDisplayGetVcount, it advances with the vblanks to stay in step with the wait functions
    double vcount_60hz = 0;
    double paused_redraw_credit = 0;
    int logged_rate = NATIVE_VBLANK_RATE;
    int last_rate = 0;
    uint64_t last_vblank_index = 0;

    const cheat::JitInvalidate invalidate_jit = [&emuenv](uint32_t address, size_t size) {
        emuenv.kernel.invalidate_jit_cache(emuenv.mem, address, size);
    };

    while (!display.abort.load()) {
        const int rate = current_vblank_rate(display);
        display.active_vblank_rate = rate;
        // the rate can change while the app runs (settings, or the window moving to another screen)
        if (rate != logged_rate) {
            if (rate != NATIVE_VBLANK_RATE)
                LOG_WARN("Emulated vblank rate: {} Hz (setting: {}, host: {} Hz)", rate, display.vblank_rate.load(), display.host_refresh_rate.load());
            logged_rate = rate;
        }
        // the host cannot sleep for less than about 1 ms, so at the highest rates several vblanks pass in one sleep
        // they are counted together, otherwise the 60 Hz time below would fall behind
        // a longer stall than a native vblank is skipped rather than caught up
        const uint64_t vblank_index = steady_time_us() * rate / 1000000;
        const uint64_t passed_vblanks = (rate == last_rate)
            ? std::clamp<uint64_t>(vblank_index - last_vblank_index, 1, rate / NATIVE_VBLANK_RATE)
            : 1;
        last_rate = rate;
        last_vblank_index = vblank_index;

        // the touch panel, the motion sensor and the cheats keep their 60 Hz whatever the vblank rate,
        // so the history they keep, their filters and their delays behave as they do on the console
        vcount_60hz += static_cast<double>(NATIVE_VBLANK_RATE * passed_vblanks) / rate;
        const uint64_t next_vcount = static_cast<uint64_t>(vcount_60hz);
        const bool native_vblank = next_vcount != display.vcount_60hz;
        {
            // Before the count goes up, so a read that waited for this vblank gets its samples
            if (native_vblank) {
                touch_vsync_update(emuenv);
                refresh_motion(emuenv.motion, emuenv.ctrl);
            }

            bool has_frame = false;
            {
                const std::lock_guard<std::mutex> guard_info(display.display_info_mutex);
                display.vblank_count += passed_vblanks;
                display.vcount_60hz = next_vcount;

                if (display.pending_primary_frame
                    && display.pending_primary_frame_vblank <= display.vblank_count.load(std::memory_order_relaxed)) {
                    display.sce_frame = *display.pending_primary_frame;
                    display.next_rendered_frame = display.sce_frame;
                    emuenv.renderer->should_display = true;
                    display.pending_primary_frame.reset();
                    display.pending_primary_frame_vblank = 0;
                }

                has_frame = static_cast<bool>(display.next_rendered_frame.base);

                // in this case, even though no new game frames are being rendered, we still need to update the screen
                if (emuenv.kernel.is_threads_paused() || (emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING)) {
                    // only display the UI/common dialog at 30 fps
                    // this is necessary so that the command buffer processing doesn't get starved
                    // with vsync enabled and a screen with a refresh rate of 60Hz or less
                    // the credit grows by 30 every second whatever the vblank rate, so the average stays at 30 fps
                    paused_redraw_credit += 30.0 * passed_vblanks / rate;
                    if (paused_redraw_credit >= 1.0) {
                        paused_redraw_credit -= 1.0;
                        emuenv.renderer->should_display = true;
                    }
                }
            }

            if (native_vblank) {
                if (has_frame)
                    emuenv.cheat.count_frame();

                // Cheat codes are re-applied on every vblank, the same way the Vita cheat plugins do.
                // The pad is read here rather than taken from the game, which may stop reading it while a button is held.
                const auto buttons = ctrl_peek_buttons(emuenv, 1);
                cheat::set_buttons(emuenv.cheat, buttons);
                auto power_buttons = buttons;
                if (emuenv.cfg.current_config.pstv_mode) {
                    for (int port = 2; port <= SCE_CTRL_MAX_WIRELESS_NUM; ++port)
                        power_buttons |= ctrl_peek_buttons(emuenv, port);
                }
                update_power_ps_button(emuenv, power_buttons);
                cheat::apply(emuenv.cheat, emuenv.mem, invalidate_jit);
            }

            // Wakes the display waits and notifies the vblank start callbacks
            // they follow the emulated vblank rate, this is what lets an app run above 60 FPS
            if (const SimpleEventRef event = emuenv.kernel.kernel_objects.find<SimpleEvent>(display.vblank_event))
                event->pulse_and_notify(VBLANK_EVENT_BIT, 0);
        }
        const uint64_t now = steady_time_us();
        // rounded up, so the sleep never ends just before the vblank
        const uint64_t next_vblank = ((now * rate / 1000000 + 1) * 1000000 + rate - 1) / rate;
        std::this_thread::sleep_for(std::chrono::microseconds(next_vblank - now));
    }
}

void start_sync_thread(EmuEnvState &emuenv) {
    // The kernel owns the event, in the table no guest UID reaches
    emuenv.display.vblank_event = emuenv.kernel.kernel_objects.add(SimpleEventRef::make(0, "SceDisplayVblank", 0, 0), emuenv.kernel.get_next_uid());
    emuenv.display.vblank_thread = std::make_unique<std::thread>(vblank_sync_thread, std::ref(emuenv));
}

SceInt32 wait_vblank_start(EmuEnvState &emuenv, ThreadState &thread, int count, bool callbacks) {
    // The reference keeps the event alive while the thread waits on it
    const SimpleEventRef event = emuenv.kernel.kernel_objects.find<SimpleEvent>(emuenv.display.vblank_event);
    if (!event)
        return SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID;
    // A wait in a callback goes one level deeper and starts from the base of the wait around it
    uint32_t &depth = thread.display_waits.depth;
    auto &bases = thread.display_waits.bases;
    const uint64_t base = bases[std::min<size_t>(depth, std::size(bases) - 1)];
    ++depth;
    if (depth < std::size(bases))
        bases[depth] = bases[depth - 1];
    SceInt32 result;
    uint64_t now;
    do {
        result = event->wait(thread, VBLANK_EVENT_BIT, nullptr, nullptr, nullptr, callbacks);
        now = emuenv.display.vblank_count;
    } while (result >= 0 && static_cast<int64_t>(now - base) < count);
    --depth;
    if (depth < std::size(bases))
        bases[depth] = now;
    return result;
}

SceInt32 wait_until_vblank(EmuEnvState &emuenv, ThreadState &thread, uint64_t target, bool callbacks) {
    const SimpleEventRef event = emuenv.kernel.kernel_objects.find<SimpleEvent>(emuenv.display.vblank_event);
    if (!event)
        return SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID;
    while (emuenv.display.vblank_count < target) {
        if (const SceInt32 result = event->wait(thread, VBLANK_EVENT_BIT, nullptr, nullptr, nullptr, callbacks); result < 0)
            return result;
    }
    return SCE_KERNEL_OK;
}

void set_next_rendered_frame(EmuEnvState &emuenv, const DisplayFrameInfo &frame, const bool next_vblank) {
    const std::lock_guard<std::mutex> lock(emuenv.display.display_info_mutex);
    auto &display = emuenv.display;
    display.setframe_vblank_counts[frame.owner_pid] = display.vblank_count.load(std::memory_order_relaxed) + (next_vblank ? 1 : 0);

    if (next_vblank) {
        display.pending_primary_frame = frame;
        display.pending_primary_frame_vblank = display.vblank_count.load(std::memory_order_relaxed) + 1;
        return;
    }

    display.pending_primary_frame.reset();
    display.pending_primary_frame_vblank = 0;
    display.sce_frame = frame;
    display.next_rendered_frame = frame;
    emuenv.renderer->should_display = true;
}

void DisplayState::deinit(KernelState &kernel) {
    abort = true;
    if (vblank_thread && vblank_thread->joinable())
        vblank_thread->join();

    vblank_thread.reset();
    abort = false;
    // The vblank thread has stopped. Removing the event ends any wait left on it and drops the
    // registered callbacks.
    kernel.kernel_objects.remove<SimpleEvent>(vblank_event, 0);
    vblank_event = 0;

    {
        const std::lock_guard<std::mutex> guard(display_info_mutex);
        sce_frame = {};
        pending_primary_frame.reset();
        pending_primary_frame_vblank = 0;
        next_rendered_frame = {};
        background_frame = {};
        active_display_pid = 0;
        process_frames.clear();
        process_frame_planes.clear();
        setframe_vblank_counts.clear();
        frame_buf_callback = 0;
        frame_buf_callback_notified_pids.clear();
    }

    vblank_count = 0;
    vcount_60hz = 0;
    vblank_rate = 60;
    power_display_off.store(false, std::memory_order_relaxed);
    // pretty sure we set this on game boot
    fullscreen = false;
}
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

#include "SceDisplay.h"
#include "../SceAppMgr/SceAppMgr.h"

#include <appmgr/functions.h>
#include <display/functions.h>
#include <display/state.h>
#include <io/state.h>
#include <kernel/callback.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <packages/functions.h>
#include <renderer/state.h>
#include <util/types.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceDisplay);

static SceInt32 display_wait(EmuEnvState &emuenv, SceUID thread_id, SceUInt32 vcount, const bool is_since_setbuf, const bool is_cb) {
    // A wait takes 1 to 0xFFFF vblanks
    if (vcount < 1 || vcount > 0xFFFF)
        return SCE_DISPLAY_ERROR_INVALID_VALUE;
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("Display wait called by unknown thread {}", thread_id);
        return static_cast<int>(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    }
    if (!valid_vblank_wait_count(vcount)) {
        LOG_ERROR("Invalid display wait count {}", vcount);
        return static_cast<int>(SCE_DISPLAY_ERROR_INVALID_VALUE);
    }
    if (is_cb)
        thread->process_callbacks();

    // A wait for the set framebuffer ends vcount - 1 vblanks after the one the framebuffer is shown from
    SceInt32 result;
    if (is_since_setbuf) {
        const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
        if (!pid)
            return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
        uint64_t last_setframe = 0;
        {
            const std::lock_guard lock(emuenv.display.display_info_mutex);
            const auto last = emuenv.display.setframe_vblank_counts.find(*pid);
            if (last != emuenv.display.setframe_vblank_counts.end())
                last_setframe = last->second;
        }
        result = wait_until_vblank(emuenv, *thread, last_setframe + vcount - 1, is_cb);
    } else {
        result = wait_vblank_start(emuenv, *thread, vcount, is_cb);
    }
    if (result < 0)
        return result;

    if (emuenv.display.abort.load())
        return SCE_DISPLAY_ERROR_NO_PIXEL_DATA;

    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(SceInt32, _sceDisplayGetFrameBuf, SceDisplayFrameBuf *pFrameBuf, SceDisplaySetBufSync sync, uint32_t *pFrameBuf_size) {
    TRACY_FUNC(_sceDisplayGetFrameBuf, pFrameBuf, sync, pFrameBuf_size);
    if (!pFrameBuf)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (pFrameBuf->size != sizeof(SceDisplayFrameBuf) && pFrameBuf->size != sizeof(SceDisplayFrameBufExt))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    else if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);

    // ignore value of sync in GetFrameBuf
    DisplayFrameInfo info;
    {
        const std::lock_guard<std::mutex> guard(emuenv.display.display_info_mutex);
        info = emuenv.display.next_rendered_frame;
    }

    // Without the lock, a write to guest memory can wait for the renderer
    pFrameBuf->base = info.base;
    pFrameBuf->pitch = info.pitch;
    pFrameBuf->pixelformat = info.pixelformat;
    pFrameBuf->width = info.image_size.x;
    pFrameBuf->height = info.image_size.y;

    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(int, _sceDisplayGetFrameBufInternal) {
    TRACY_FUNC(_sceDisplayGetFrameBufInternal);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, _sceDisplayGetMaximumFrameBufResolution, SceInt32 *width, SceInt32 *height) {
    TRACY_FUNC(_sceDisplayGetMaximumFrameBufResolution, width, height);
    if (!width || !height)
        return 0;
    if (emuenv.cfg.current_config.pstv_mode) {
        *width = 1920;
        *height = 1088;
    } else {
        // Only these high resolution titles get the 1280 by 725 framebuffer
        const auto io_context = get_process_io_context(emuenv, thread_id, export_name);
        if (!io_context)
            return RET_ERROR(io_context.error());
        const auto &title_id = io_context->io->title_id;
        bool cond = (title_id == "PCSG80001")
            || (title_id == "PCSG80007")
            || (title_id == "PCSG00318")
            || (title_id == "PCSG00319")
            || (title_id == "PCSG00320")
            || (title_id == "PCSG00321")
            || (title_id == "PCSH00059");
        if (cond) {
            *width = 1280;
            *height = 725;
        } else {
            *width = 960;
            *height = 544;
        }
    }
    return 0;
}

EXPORT(int, _sceDisplayGetResolutionInfoInternal) {
    TRACY_FUNC(_sceDisplayGetResolutionInfoInternal);
    return UNIMPLEMENTED();
}

// Tells if a frame of this size can be sent to the display. By default these are the sizes the main display
// shows: the 1280 wide sizes are the ones the high resolution titles get, and the 1088 high ones need PS TV mode.
// With the Stretch the Display Area option the other sizes are accepted too, so that a patch can make an app
// send a frame with another aspect ratio, for example a 1280x544 one for a 21:9 screen.
static bool is_display_resolution(EmuEnvState &emuenv, SceUInt32 width, SceUInt32 height) {
    if (emuenv.cfg.current_config.stretch_the_display_area) {
        // Only empty and too large frames are refused. The limit keeps the size calculations below in 32 bits
        // and the frame within what the renderers can handle. The Vulkan renderer leaves a frame larger than the
        // device image limit black.
        constexpr SceUInt32 MAX_STRETCH_DIMENSION = 8192;
        return width != 0 && height != 0 && width <= MAX_STRETCH_DIMENSION && height <= MAX_STRETCH_DIMENSION;
    }
    if ((width == 480 && height == 272) || (width == 640 && height == 368) || (width == 720 && height == 408) || (width == 704 && height == 488) || (width == 960 && height == 544))
        return true;
    if (width == 1280 && (height == 725 || height == 736))
        return true;
    return emuenv.cfg.current_config.pstv_mode && height == 1088 && (width == 1440 || width == 1920);
}

static void notify_frame_buf_callback(EmuEnvState &emuenv, SceUID process_id) {
    SceUID callback_id = 0;
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        callback_id = emuenv.display.frame_buf_callback;
        if (callback_id == 0 || !emuenv.display.frame_buf_callback_notified_pids.insert(process_id).second)
            return;
    }

    const CallbackRef callback = emuenv.kernel.objects.find<Callback>(callback_id);
    const ThreadStatePtr owner = callback ? emuenv.kernel.get_thread(callback->thread_id) : nullptr;
    if (!callback || !owner) {
        {
            const std::lock_guard lock(emuenv.display.display_info_mutex);
            if (emuenv.display.frame_buf_callback == callback_id) {
                emuenv.display.frame_buf_callback = 0;
                emuenv.display.frame_buf_callback_notified_pids.clear();
            }
        }
        LOG_WARN("Display framebuffer callback {} could not be notified for process {}", callback_id, process_id);
        return;
    }

    owner->notify_callback(*callback, process_id, SCE_UID_INVALID_UID);
    LOG_TRACE("Display framebuffer callback {} notified for process {}", callback_id, process_id);
}

EXPORT(SceInt32, _sceDisplaySetFrameBuf, const SceDisplayFrameBuf *pFrameBuf, SceDisplaySetBufSync sync, uint32_t *pFrameBuf_size) {
    TRACY_FUNC(_sceDisplaySetFrameBuf, pFrameBuf, sync, pFrameBuf_size);
    if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);
    if (!pFrameBuf)
        return SCE_DISPLAY_ERROR_OK;
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (pFrameBuf->size != sizeof(SceDisplayFrameBuf) && pFrameBuf->size != sizeof(SceDisplayFrameBufExt))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    // The base must be set and 256 byte aligned
    if (!pFrameBuf->base || pFrameBuf->base.address() % 0x100)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (pFrameBuf->pitch % 64)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_PITCH);
    // A user caller sets the A8B8G8R8 or the A2B10G10R10 format, each with or without bit 0x8000
    // TODO: the renderers upload a frame with no GXM surface as A8B8G8R8, so an A2B10G10R10 one shows wrong colors
    if ((pFrameBuf->pixelformat & ~0x8000U) != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8 && (pFrameBuf->pixelformat & ~0x8000U) != SCE_DISPLAY_PIXELFORMAT_A2B10G10R10)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_PIXELFORMAT);
    if (!is_display_resolution(emuenv, pFrameBuf->width, pFrameBuf->height))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_RESOLUTION);
    // At most 511 pixels of row padding
    if (pFrameBuf->width > pFrameBuf->pitch || pFrameBuf->pitch - pFrameBuf->width >= 512)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_PITCH);
    // The display takes the physical address of the framebuffer after the other checks, which faults
    // for memory that isn't mapped
    if (!is_valid_addr_len(mem, pFrameBuf->base.address(), pFrameBuf->pitch * pFrameBuf->height * 4))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);

    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (sync == SCE_DISPLAY_SETBUF_IMMEDIATE) {
        // we are supposed to swap the displayed buffer in the middle of the frame
        // which we do not support
        STUBBED("SCE_DISPLAY_SETBUF_IMMEDIATE is not supported");
    }

    DisplayFrameInfo info;
    info.base = pFrameBuf->base;
    info.pitch = pFrameBuf->pitch;
    info.pixelformat = pFrameBuf->pixelformat;
    info.image_size.x = pFrameBuf->width;
    info.image_size.y = pFrameBuf->height;
    info.owner_pid = *process_id;
    set_next_rendered_frame(emuenv, info, sync == SCE_DISPLAY_SETBUF_NEXTFRAME);
    notify_frame_buf_callback(emuenv, *process_id);
    emuenv.frame_count.fetch_add(1, std::memory_order_relaxed);

#ifdef TRACY_ENABLE
    FrameMarkNamed("SCE frame buffer"); // Tracy - Secondary frame end mark for the emulated frame buffer
#endif

    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(int, _sceDisplaySetFrameBufForCompat) {
    TRACY_FUNC(_sceDisplaySetFrameBufForCompat);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceDisplaySetFrameBufInternal) {
    TRACY_FUNC(_sceDisplaySetFrameBufInternal);
    return UNIMPLEMENTED();
}

EXPORT(int, sceDisplayGetPrimaryHead) {
    TRACY_FUNC(sceDisplayGetPrimaryHead);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceDisplayGetRefreshRate, float *pFps) {
    TRACY_FUNC(sceDisplayGetRefreshRate, pFps);
    if (!pFps)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    *pFps = 59.94005f;
    return 0;
}

EXPORT(SceInt32, sceDisplayGetVcount) {
    TRACY_FUNC(sceDisplayGetVcount);
    return static_cast<SceInt32>(emuenv.display.vcount_60hz.load()) & 0xFFFF;
}

EXPORT(int, sceDisplayGetVcountInternal) {
    TRACY_FUNC(sceDisplayGetVcountInternal);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceDisplayRegisterVblankStartCallback, SceUID uid) {
    TRACY_FUNC(sceDisplayRegisterVblankStartCallback, uid);

    CallbackRef callback = emuenv.kernel.objects.find<Callback>(uid);
    if (!callback)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);

    const SimpleEventRef event = emuenv.kernel.kernel_objects.find<SimpleEvent>(emuenv.display.vblank_event);
    if (!event)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    return event->register_callback(emuenv.kernel, std::move(callback), SCE_UID_INVALID_UID);
}

EXPORT(SceInt32, SceDisplayForDriver_6E22990E, SceUID callbackId) {
    TRACY_FUNC(SceDisplayForDriver_6E22990E, callbackId);

    const CallbackRef callback = emuenv.kernel.objects.find<Callback>(callbackId);
    if (!callback)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    const ThreadStatePtr owner = emuenv.kernel.get_thread(callback->thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!owner || &caller->cpu->mem != &owner->cpu->mem)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);

    const std::lock_guard lock(emuenv.display.display_info_mutex);
    emuenv.display.frame_buf_callback = callbackId;
    emuenv.display.frame_buf_callback_notified_pids.clear();
    LOG_TRACE("Display framebuffer callback {} registered by thread {}", callbackId, thread_id);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceDisplayUnregisterVblankStartCallback, SceUID uid) {
    TRACY_FUNC(sceDisplayUnregisterVblankStartCallback, uid);
    // A UID of any class passes, one that names no object does not
    if (!emuenv.kernel.objects.find(uid))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_CALLBACK_ID);

    const SimpleEventRef event = emuenv.kernel.kernel_objects.find<SimpleEvent>(emuenv.display.vblank_event);
    if (!event)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    if (const SceInt32 error = event->unregister_callback(uid))
        return RET_ERROR(error);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, sceDisplayWaitSetFrameBuf) {
    TRACY_FUNC(sceDisplayWaitSetFrameBuf);
    return display_wait(emuenv, thread_id, 1, true, false);
}

EXPORT(SceInt32, sceDisplayWaitSetFrameBufCB) {
    TRACY_FUNC(sceDisplayWaitSetFrameBufCB);
    return display_wait(emuenv, thread_id, 1, true, true);
}

EXPORT(SceInt32, sceDisplayWaitSetFrameBufMulti, SceUInt vcount) {
    TRACY_FUNC(sceDisplayWaitSetFrameBufMulti, vcount);
    return display_wait(emuenv, thread_id, vcount, true, false);
}

EXPORT(SceInt32, sceDisplayWaitSetFrameBufMultiCB, SceUInt vcount) {
    TRACY_FUNC(sceDisplayWaitSetFrameBufMultiCB, vcount);
    return display_wait(emuenv, thread_id, vcount, true, true);
}

EXPORT(SceInt32, sceDisplayWaitVblankStart) {
    TRACY_FUNC(sceDisplayWaitVblankStart);
    return display_wait(emuenv, thread_id, 1, false, false);
}

EXPORT(SceInt32, sceDisplayWaitVblankStartCB) {
    TRACY_FUNC(sceDisplayWaitVblankStartCB);
    return display_wait(emuenv, thread_id, 1, false, true);
}

EXPORT(SceInt32, sceDisplayWaitVblankStartMulti, SceUInt vcount) {
    TRACY_FUNC(sceDisplayWaitVblankStartMulti, vcount);
    return display_wait(emuenv, thread_id, vcount, false, false);
}

EXPORT(SceInt32, sceDisplayWaitVblankStartMultiCB, SceUInt vcount) {
    TRACY_FUNC(sceDisplayWaitVblankStartMultiCB, vcount);
    return display_wait(emuenv, thread_id, vcount, false, true);
}

EXPORT(SceInt32, SceDisplayForDriver_6B198052, SceUInt head, SceUInt setting, SceUInt alpha) {
    TRACY_FUNC(SceDisplayForDriver_6B198052, head, setting, alpha);
    if (head > 1)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_HEAD);
    if (alpha > 0x100)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    bool changed = false;
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        auto &config = emuenv.display.merge_configs[head];
        changed = config.setting != setting || config.alpha != alpha;
        config.setting = setting;
        config.alpha = alpha;
    }
    if (changed)
        emuenv.renderer->should_display = true;
    return SCE_DISPLAY_ERROR_OK;
}

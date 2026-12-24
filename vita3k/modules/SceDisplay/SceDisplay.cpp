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

#include <display/functions.h>
#include <display/state.h>
#include <io/state.h>
#include <kernel/state.h>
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

    // A wait for the set framebuffer ends vcount - 1 vblanks after the one the framebuffer is shown from
    const SceInt32 result = is_since_setbuf
        ? wait_until_vblank(emuenv, *thread, emuenv.display.last_setframe_vblank_count + vcount - 1, is_cb)
        : wait_vblank_start(emuenv, *thread, vcount, is_cb);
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
    if (emuenv.cfg.pstv_mode) {
        *width = 1920;
        *height = 1088;
    } else {
        // Only these high resolution titles get the 1280 by 725 framebuffer
        auto &title_id = emuenv.io.title_id;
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
    return emuenv.cfg.pstv_mode && height == 1088 && (width == 1440 || width == 1920);
}

EXPORT(SceInt32, _sceDisplaySetFrameBuf, const SceDisplayFrameBuf *pFrameBuf, SceDisplaySetBufSync sync, uint32_t *pFrameBuf_size) {
    TRACY_FUNC(_sceDisplaySetFrameBuf, pFrameBuf, sync, pFrameBuf_size);
    if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);
    if (!pFrameBuf)
        return SCE_DISPLAY_ERROR_OK;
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
    if (!is_valid_addr_len(emuenv.mem, pFrameBuf->base.address(), pFrameBuf->pitch * pFrameBuf->height * 4))
        return RET_ERROR(SCE_KERNEL_ERROR_VA2PA_FAULT);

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
    set_next_rendered_frame(emuenv, info, sync == SCE_DISPLAY_SETBUF_NEXTFRAME);
    emuenv.frame_count++;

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

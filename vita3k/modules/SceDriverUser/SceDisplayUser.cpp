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

#include "../SceDisplay/SceDisplay.h"
#include <cpu/state.h>
#include <display/guest_frame.h>
#include <display/process_frames.h>
#include <kernel/state.h>
#include <kernel/thread/lightweight.h>
#include <kernel/thread/thread_state.h>
#include <module/module.h>
#include <renderer/state.h>

#include <util/tracy.h>

#include <expected>
#include <mutex>
#include <new>
#include <set>

TRACY_MODULE_NAME(SceDisplayUser);

static std::expected<SceDisplayFrameBuf, SceDisplayErrorCode> read_frame(MemState &mem, Ptr<const SceDisplayFrameBuf> address) {
    SceDisplayFrameBuf frame{};
    if (!address || !threadmgr::copy_sync_guest_bytes(mem, address.address(), &frame, sizeof(frame), false))
        return std::unexpected(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (frame.size != sizeof(SceDisplayFrameBuf) && frame.size != sizeof(SceDisplayFrameBuf2))
        return std::unexpected(SCE_DISPLAY_ERROR_INVALID_VALUE);
    if (frame.size == sizeof(SceDisplayFrameBuf2)) {
        SceDisplayFrameBuf2 extended{};
        if (!threadmgr::copy_sync_guest_bytes(mem, address.address(), &extended, sizeof(extended), false))
            return std::unexpected(SCE_DISPLAY_ERROR_INVALID_ADDR);
        if (extended.size != sizeof(extended))
            return std::unexpected(SCE_DISPLAY_ERROR_INVALID_VALUE);
        frame = extended;
    }
    return frame;
}

EXPORT(SceInt32, sceDisplayGetFrameBuf, SceDisplayFrameBuf *pFrameBuf, SceDisplaySetBufSync sync) {
    TRACY_FUNC(sceDisplayGetFrameBuf, pFrameBuf, sync);
    if (!pFrameBuf)
        return SCE_DISPLAY_ERROR_INVALID_ADDR;
    if ((pFrameBuf->size & 0xfffffffb) != 0x18)
        return SCE_DISPLAY_ERROR_INVALID_VALUE;

    uint32_t pFrameBuf_size = pFrameBuf->size;
    return CALL_EXPORT(_sceDisplayGetFrameBuf, pFrameBuf, sync, &pFrameBuf_size);
}

EXPORT(SceInt32, sceDisplayGetFrameBufInternal, uint32_t head, uint32_t plane, Ptr<SceDisplayFrameBuf> pFrameBuf, SceDisplaySetBufSync sync) {
    TRACY_FUNC(sceDisplayGetFrameBufInternal, head, plane, pFrameBuf, sync);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !pid)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (head > 1 || plane > 1)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_HEAD);
    if (!pFrameBuf)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);

    auto &mem = caller->cpu->mem;
    SceDisplayFrameBuf frame{};
    if (!threadmgr::copy_sync_guest_bytes(mem, pFrameBuf.address(), &frame, sizeof(frame), false))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (frame.size != sizeof(SceDisplayFrameBuf) && frame.size != sizeof(SceDisplayFrameBuf2))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_VALUE);
    SceDisplayFrameBuf2 result{};
    if (!threadmgr::copy_sync_guest_bytes(mem, pFrameBuf.address(), &result, frame.size, false))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);

    DisplayFrameInfo info{};
    {
        const std::lock_guard lock(emuenv.display.display_info_mutex);
        const auto planes = emuenv.display.process_frame_planes.find(*pid);
        if (planes != emuenv.display.process_frame_planes.end() && planes->second[plane].base) {
            info = planes->second[plane];
        } else {
            const auto process_frame = emuenv.display.process_frames.find(*pid);
            info = process_frame != emuenv.display.process_frames.end() ? process_frame->second : emuenv.display.sce_frame;
        }
    }
    result.base = info.base;
    result.pitch = info.pitch;
    result.pixelformat = info.pixelformat;
    result.width = static_cast<uint32_t>(info.image_size.x);
    result.height = static_cast<uint32_t>(info.image_size.y);
    if (!threadmgr::copy_sync_guest_bytes(mem, pFrameBuf.address(), &result, frame.size, true))
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(SceInt32, sceDisplayGetMaximumFrameBufResolution, SceInt32 *width, SceInt32 *height) {
    TRACY_FUNC(sceDisplayGetMaximumFrameBufResolution, width, height);
    return CALL_EXPORT(_sceDisplayGetMaximumFrameBufResolution, width, height);
}

EXPORT(int, sceDisplayGetResolutionInfoInternal) {
    TRACY_FUNC(sceDisplayGetResolutionInfoInternal);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceDisplaySetFrameBuf, Ptr<const SceDisplayFrameBuf> pFrameBuf, SceDisplaySetBufSync sync) {
    TRACY_FUNC(sceDisplaySetFrameBuf, pFrameBuf, sync);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    const auto pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!thread || !pid)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    auto &mem = thread->cpu->mem;
    const bool primary = emuenv.kernel.is_primary_address_space(mem);
    if (!pFrameBuf) {
        if (primary) {
            uint32_t size = 0;
            return CALL_EXPORT(_sceDisplaySetFrameBuf, nullptr, sync, &size);
        }
        if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
            return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);
        if (display::clear_process_frame(emuenv.display, *pid))
            emuenv.renderer->should_display = true;
        return SCE_DISPLAY_ERROR_OK;
    }

    const auto request = read_frame(mem, pFrameBuf);
    if (!request)
        return RET_ERROR(request.error());
    const SceDisplayFrameBuf &frame_buf = *request;
    if (primary) {
        uint32_t size = frame_buf.size;
        return CALL_EXPORT(_sceDisplaySetFrameBuf, &frame_buf, sync, &size);
    }
    if (!frame_buf.base)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    if (frame_buf.pitch < frame_buf.width)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_PITCH);
    if (frame_buf.pixelformat != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_PIXELFORMAT);
    if (sync != SCE_DISPLAY_SETBUF_NEXTFRAME && sync != SCE_DISPLAY_SETBUF_IMMEDIATE)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_UPDATETIMING);
    if (frame_buf.width < 480 || frame_buf.height < 272 || frame_buf.pitch < 480
        || frame_buf.width > 1920 || frame_buf.height > 1088)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_RESOLUTION);
    if (sync == SCE_DISPLAY_SETBUF_IMMEDIATE)
        STUBBED("SCE_DISPLAY_SETBUF_IMMEDIATE is not supported");

    bool log_framebuffer = false;
    {
        static std::mutex log_mutex;
        static std::set<std::pair<SceUID, Address>> logged_framebuffers;
        const std::lock_guard lock(log_mutex);
        log_framebuffer = logged_framebuffers.emplace(*pid, frame_buf.base.address()).second;
    }
    if (log_framebuffer) {
        LOG_DEBUG("Secondary display framebuffer: pid={}, base={:#x}, pitch={}, size={}x{}, pixel_format={:#x}, sync={}",
            *pid, frame_buf.base.address(), frame_buf.pitch, frame_buf.width, frame_buf.height,
            static_cast<uint32_t>(frame_buf.pixelformat), static_cast<int>(sync));
    }

    DisplayFrameInfo frame{};
    frame.base = frame_buf.base;
    frame.pitch = frame_buf.pitch;
    frame.pixelformat = frame_buf.pixelformat;
    frame.image_size = { static_cast<int32_t>(frame_buf.width), static_cast<int32_t>(frame_buf.height) };
    frame.owner_pid = *pid;
    try {
        if (!display::capture_software_frame(mem, frame))
            return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
        if (display::submit_process_frame(emuenv.display, *pid, std::move(frame), 0, sync == SCE_DISPLAY_SETBUF_NEXTFRAME)) {
            emuenv.frame_count.fetch_add(1, std::memory_order_relaxed);
            emuenv.renderer->should_display = true;
        }
    } catch (const std::bad_alloc &) {
        return RET_ERROR(SCE_DISPLAY_ERROR_NO_PIXEL_DATA);
    }
    LOG_WARN_ONCE("Secondary display uses software framebuffer snapshots and simplified Shell alpha composition");
    return SCE_DISPLAY_ERROR_OK;
}

EXPORT(int, sceDisplaySetFrameBufForCompat) {
    TRACY_FUNC(sceDisplaySetFrameBufForCompat);
    return UNIMPLEMENTED();
}

EXPORT(int, sceDisplaySetFrameBufInternal, uint32_t maybe_buffer_idx, uint32_t unkn, SceDisplayFrameBuf *pFrameBuf, SceDisplaySetBufSync sync) {
    TRACY_FUNC(sceDisplaySetFrameBufInternal, maybe_buffer_idx, unkn, pFrameBuf, sync);
    // only render for frame buffer 0 or we'll get double fps
    if (maybe_buffer_idx != 0)
        return 0;

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_DISPLAY_ERROR_INVALID_ADDR);
    return CALL_EXPORT(sceDisplaySetFrameBuf, Ptr<const SceDisplayFrameBuf>(pFrameBuf, caller->cpu->mem), sync);
}

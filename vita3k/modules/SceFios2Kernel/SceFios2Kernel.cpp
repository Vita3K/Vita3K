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

#include "SceFios2Kernel.h"

#include <io/functions.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <util/tracy.h>

#include <algorithm>
#include <cstring>

TRACY_MODULE_NAME(SceFios2Kernel);

EXPORT(int, _sceFiosKernelOverlayDHChstatSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayDHCloseSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayDHOpenSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayDHReadSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayDHStatSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayDHSyncSync) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayGetRecommendedScheduler) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayModify) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayModifyForProcess) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceFiosKernelOverlayAddForProcess, SceUID pid, const SceFiosProcessOverlay *overlay, SceUID *out_id) {
    TRACY_FUNC(_sceFiosKernelOverlayAddForProcess, pid, overlay, out_id);
    if (!out_id)
        return SCE_FIOS_ERROR_NULL_OUT_ID;
    *out_id = 0;
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_INVALID_PROCESS;
    if (!overlay)
        return SCE_FIOS_ERROR_INVALID_OVERLAY;
    const auto id = create_overlay(emuenv.io, pid, *overlay);
    if (id < 0)
        return id;
    *out_id = id;
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, SceFiosProcessOverlay *out) {
    TRACY_FUNC(_sceFiosKernelOverlayGetInfoForProcess, pid, id, out);
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_INVALID_PROCESS;
    const std::lock_guard lock(emuenv.io.overlay_mutex);
    const auto &table = emuenv.io.overlays;
    const auto it = std::ranges::find(table, id, &FiosOverlay::id);
    if (!out || it == table.end() || it->process_id != pid)
        return SCE_FIOS_ERROR_INVALID_OVERLAY;
    *out = {};
    out->type = it->type;
    out->order = it->order;
    out->process_id = pid;
    out->id = id;
    out->dst_size = static_cast<uint16_t>(it->dst.size());
    out->src_size = static_cast<uint16_t>(it->src.size());
    std::memcpy(out->dst, it->dst.c_str(), it->dst.size() + 1);
    std::memcpy(out->src, it->src.c_str(), it->src.size() + 1);
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayGetList, SceUID pid, uint8_t low, uint8_t high, const FiosListOptions *opt) {
    TRACY_FUNC(_sceFiosKernelOverlayGetList, pid, low, high, opt);
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_INVALID_PROCESS;
    if (!opt)
        return SCE_FIOS_ERROR_INVALID_OVERLAY;
    const auto capacity = std::min<size_t>(opt->capacity, opt->bytes / sizeof(SceUID));
    auto *ids = opt->ids.get(emuenv.mem);
    SceSize count = 0;
    const std::lock_guard lock(emuenv.io.overlay_mutex);
    for (const auto &overlay : emuenv.io.overlays) {
        if (overlay.process_id != pid || overlay.order < low || overlay.order > high)
            continue;
        if (ids && count < capacity)
            ids[count] = overlay.id;
        ++count;
    }
    if (opt->count)
        *opt->count.get(emuenv.mem) = count;
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id) {
    TRACY_FUNC(_sceFiosKernelOverlayRemoveForProcess, pid, id);
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_INVALID_PROCESS;
    const std::lock_guard lock(emuenv.io.overlay_mutex);
    auto &table = emuenv.io.overlays;
    const auto it = std::ranges::find(table, id, &FiosOverlay::id);
    if (it == table.end() || it->process_id != pid)
        return SCE_FIOS_ERROR_INVALID_OVERLAY;
    table.erase(it);
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayThreadIsDisabled) {
    TRACY_FUNC(_sceFiosKernelOverlayThreadIsDisabled);
    return emuenv.kernel.get_thread(thread_id)->fios_overlays_disabled;
}

EXPORT(int, _sceFiosKernelOverlayThreadSetDisabled, int disabled) {
    TRACY_FUNC(_sceFiosKernelOverlayThreadSetDisabled, disabled);
    emuenv.kernel.get_thread(thread_id)->fios_overlays_disabled = disabled != 0;
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int mode, const char *input, const FiosRangeOptions *opt) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveWithRangeSync, pid, mode, input, opt);
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_INVALID_PROCESS;
    if (!input || !opt || (!opt->output && opt->output_size))
        return SCE_FIOS_ERROR_INVALID_PATH;
    constexpr SceSize max_path = 0x400;
    if (opt->output_size > max_path)
        return SCE_KERNEL_ERROR_NO_MEMORY;

    // The logical path limit and the number of bytes copied back are independent.
    const auto copy = [&](std::string_view value, int status) {
        const size_t size = opt->output_size;
        if (size) {
            char *out = opt->output.get(emuenv.mem);
            const auto length = std::min(value.size(), size);
            std::memmove(out, value.data(), length);
            std::memset(out + length, 0, size - length);
        }
        return status;
    };
    if (opt->limit > max_path)
        return copy("", SCE_FIOS_ERROR_INVALID_SIZE);
    if (opt->low > opt->high || CALL_EXPORT(_sceFiosKernelOverlayThreadIsDisabled))
        return copy("", SCE_FIOS_ERROR_INVALID_RANGE);
    if (strnlen(input, opt->limit) == opt->limit)
        return copy("", SCE_FIOS_ERROR_PATH_TOO_LONG);
    if (mode != 0 && mode != 1)
        return copy(input, SCE_FIOS_ERROR_INVALID_MODE);

    const auto path = resolve_path(emuenv.io, emuenv.vita_fs_path, pid, input, mode == 1, opt->low, opt->high);
    if (path.size() >= opt->limit)
        return copy(input, SCE_FIOS_ERROR_INVALID_PATH);
    return copy(path, 0);
}

EXPORT(int, _sceFiosKernelOverlayResolveSync, SceUID pid, int mode, const char *input, const FiosResolveOptions *opt) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveSync, pid, mode, input, opt);
    if (!opt)
        return SCE_FIOS_ERROR_INVALID_PATH;
    const FiosRangeOptions range{ opt->output, opt->limit, 0, 0x7F, 0, opt->input_size, opt->output_size, {} };
    return CALL_EXPORT(_sceFiosKernelOverlayResolveWithRangeSync, pid, mode, input, &range);
}

EXPORT(int, _sceFiosKernelOverlayAdd, const SceFiosProcessOverlay *overlay, SceUID *out_id) {
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, PROCESS_ID, overlay, out_id);
}

EXPORT(int, _sceFiosKernelOverlayRemove, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, PROCESS_ID, id);
}

EXPORT(int, _sceFiosKernelOverlayGetInfo, SceUID id, SceFiosProcessOverlay *out) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, PROCESS_ID, id, out);
}

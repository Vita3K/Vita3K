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

#include <module/module.h>

#include "../SceAppMgr/SceAppMgr.h"
#include "io/functions.h"
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2User);

enum SceFiosErrorCode {
    SCE_FIOS_OK = 0
};

typedef SceUID SceFiosOverlayID;

enum SceFiosOverlayResolveMode {
    SCE_FIOS_OVERLAY_RESOLVE_FOR_READ = 0,
    SCE_FIOS_OVERLAY_RESOLVE_FOR_WRITE = 1
};

template <>
std::string to_debug_str<SceFiosOverlayResolveMode>(const MemState &mem, SceFiosOverlayResolveMode type) {
    switch (type) {
    case SCE_FIOS_OVERLAY_RESOLVE_FOR_READ:
        return "SCE_FIOS_OVERLAY_RESOLVE_FOR_READ";
    case SCE_FIOS_OVERLAY_RESOLVE_FOR_WRITE:
        return "SCE_FIOS_OVERLAY_RESOLVE_FOR_WRITE";
    }
    return std::to_string(type);
}

EXPORT(int, sceFiosOverlayAddForProcess02, SceUID processId, SceFiosProcessOverlay *pOverlay, SceFiosOverlayID *pOutID) {
    TRACY_FUNC(sceFiosOverlayAddForProcess02, processId, pOverlay, pOutID);
    if (pOverlay->type > SCE_FIOS_OVERLAY_TYPE_WRITABLE) {
        LOG_WARN("Invalid overlay type {}.", fmt::underlying(pOverlay->type));
        return static_cast<int>(0x8082001au);
    }

    *pOutID = create_overlay(emuenv.io, pOverlay);

    return SCE_FIOS_OK;
}

EXPORT(int, sceFiosOverlayGetInfoForProcess02) {
    TRACY_FUNC(sceFiosOverlayGetInfoForProcess02);
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosOverlayGetList02, SceUID processId, uint32_t minOrder, uint32_t maxOrder, SceFiosOverlayID *pOutIDs, SceUInt32 maxIDs, SceUInt32 *pActualIDs) {
    TRACY_FUNC(sceFiosOverlayGetList02, processId, minOrder, maxOrder, pOutIDs, maxIDs, pActualIDs);
    IOState *io = processId > 0 ? find_process_io_by_pid(emuenv, processId) : nullptr;
    if (processId <= 0) {
        const auto caller = emuenv.kernel.get_thread(thread_id);
        if (!caller)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
        io = find_process_io(emuenv, caller->cpu->mem);
    }
    if (!io)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const std::lock_guard<std::mutex> guard(io->overlay_mutex);

    std::vector<SceFiosOverlayID> overlay_ids;
    for (const auto &overlay : io->overlays) {
        if (overlay.order >= minOrder && overlay.order <= maxOrder)
            overlay_ids.push_back(overlay.id);
    }

    if (pActualIDs)
        *pActualIDs = overlay_ids.size();

    if (pOutIDs)
        memcpy(pOutIDs, overlay_ids.data(), std::min<uint32_t>(overlay_ids.size(), maxIDs) * sizeof(SceFiosOverlayID));

    return SCE_FIOS_OK;
}

EXPORT(int, sceFiosOverlayGetRecommendedScheduler02, int param1, const char *path) {
    TRACY_FUNC(sceFiosOverlayGetRecommendedScheduler02, param1, path);
    // reversed engineered
    if (param1 <= 1)
        return 0;

    // returns if path starts with hostk: with k an integer
    if (strlen(path) < strlen("host0:"))
        return 0;

    return memcmp(path, "host", 4) == 0 && path[4] <= '9' && path[5] == ':';
}

EXPORT(int, sceFiosOverlayModifyForProcess02) {
    TRACY_FUNC(sceFiosOverlayModifyForProcess02);
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosOverlayRemoveForProcess02) {
    TRACY_FUNC(sceFiosOverlayRemoveForProcess02);
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosOverlayResolveSync02) {
    TRACY_FUNC(sceFiosOverlayResolveSync02);
    return UNIMPLEMENTED();
}

EXPORT(int, sceFiosOverlayResolveWithRangeSync02, SceUID processId, SceFiosOverlayResolveMode resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceUInt32 maxPath, SceUInt32 min_order, SceUInt32 max_order) {
    TRACY_FUNC(sceFiosOverlayResolveWithRangeSync02, processId, resolveFlag, pInPath, pOutPath, maxPath, min_order, max_order);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (processId != PSP2_KERNEL_PROCESS_ID_SELF && (!identity || identity->pid != processId)) {
        LOG_ERROR("{}: overlay resolution for another process {} is not implemented", export_name, processId);
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    bool apply_overlays = true;
    {
        const std::lock_guard lock(context->io->overlay_mutex);
        apply_overlays = !context->io->fios_overlay_disabled_threads.contains(thread_id);
    }
    const int result = resolve_overlay_path_guest(*context->io, mem, pInPath, pOutPath, maxPath, resolveFlag, min_order, max_order, emuenv.vita_fs_path, export_name, apply_overlays);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, sceFiosOverlayThreadIsDisabled02) {
    TRACY_FUNC(sceFiosOverlayThreadIsDisabled02);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const std::lock_guard lock(context->io->overlay_mutex);
    return context->io->fios_overlay_disabled_threads.contains(thread_id) ? 1 : 0;
}

EXPORT(int, sceFiosOverlayThreadSetDisabled02, int disabled) {
    TRACY_FUNC(sceFiosOverlayThreadSetDisabled02, disabled);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const std::lock_guard lock(context->io->overlay_mutex);
    if (disabled)
        context->io->fios_overlay_disabled_threads.insert(thread_id);
    else
        context->io->fios_overlay_disabled_threads.erase(thread_id);
    return SCE_FIOS_OK;
}

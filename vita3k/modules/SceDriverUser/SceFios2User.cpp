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
#include "../SceFios2Kernel/SceFios2Kernel.h"
#include "io/functions.h"
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2User);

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

EXPORT(int, sceFiosOverlayAddForProcess02, SceUID processId, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceFiosOverlayID> pOutID) {
    TRACY_FUNC(sceFiosOverlayAddForProcess02, processId, pOverlay, pOutID);
    return CALL_EXPORT(sceFiosKernelOverlayAddForProcess02, processId, pOverlay, pOutID);
}

EXPORT(int, sceFiosOverlayGetInfoForProcess02, SceUID processId, SceFiosOverlayID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    TRACY_FUNC(sceFiosOverlayGetInfoForProcess02, processId, id, pOutOverlay);
    return CALL_EXPORT(sceFiosKernelOverlayGetInfoForProcess02, processId, id, pOutOverlay);
}

EXPORT(int, sceFiosOverlayGetList02, SceUID processId, uint32_t minOrder, uint32_t maxOrder, Ptr<SceFiosOverlayID> pOutIDs, SceUInt32 maxIDs, Ptr<SceUInt32> pActualIDs) {
    TRACY_FUNC(sceFiosOverlayGetList02, processId, minOrder, maxOrder, pOutIDs, maxIDs, pActualIDs);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    const auto caller = emuenv.kernel.get_process_identity(mem);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const SceUID target_pid = processId == PSP2_KERNEL_PROCESS_ID_SELF ? caller->pid : processId;
    const bool privileged = caller->is_firmware_app();
    if ((target_pid != caller->pid && !privileged) || (target_pid == -1 && !privileged))
        return RET_ERROR(SCE_FIOS_ERROR_ACCESS);
    IOState *io = target_pid == -1 || target_pid == caller->pid ? context->io : find_process_io_by_pid(emuenv, target_pid);
    if (!io)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    if (maxIDs > 0x200 / sizeof(SceFiosOverlayID) || (!pOutIDs && maxIDs))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);

    std::vector<SceFiosOverlayID> overlay_ids;
    {
        const auto store = target_pid == -1 ? context->io->global_fios_overlays : nullptr;
        const auto &overlays = store ? store->overlays : io->overlays;
        auto &overlay_mutex = store ? store->mutex : io->overlay_mutex;
        const std::lock_guard lock(overlay_mutex);
        for (const auto &overlay : overlays) {
            const bool accessible = privileged || (target_pid == caller->pid && overlay.process_id == caller->pid && static_cast<int8_t>(overlay.order) >= 0);
            if (accessible && overlay.order >= minOrder && overlay.order <= maxOrder)
                overlay_ids.push_back(overlay.id);
        }
    }
    if (pOutIDs) {
        const auto count = static_cast<uint32_t>(std::min<size_t>(overlay_ids.size(), maxIDs));
        if (count && !write_guest_memory(mem, pOutIDs.address(), overlay_ids.data(), count * sizeof(SceFiosOverlayID)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const uint32_t actual = static_cast<uint32_t>(overlay_ids.size());
    if (pActualIDs && !write_guest_memory(mem, pActualIDs.address(), &actual, sizeof(actual)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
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

EXPORT(int, sceFiosOverlayRemoveForProcess02, SceUID processId, SceFiosOverlayID id) {
    TRACY_FUNC(sceFiosOverlayRemoveForProcess02, processId, id);
    return CALL_EXPORT(sceFiosKernelOverlayRemoveForProcess02, processId, id);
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
    IOState *target_io = processId == PSP2_KERNEL_PROCESS_ID_SELF ? context->io : find_process_io_by_pid(emuenv, processId);
    if (!target_io) {
        LOG_ERROR("{}: no IO state for process {}", export_name, processId);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    }
    SceUInt32 effective_min_order = min_order;
    {
        const std::lock_guard lock(context->io->overlay_mutex);
        if (context->io->fios_overlay_disabled_threads.contains(thread_id))
            effective_min_order = 0x80;
    }
    const int result = resolve_overlay_path_guest(*target_io, mem, pInPath, pOutPath, maxPath, resolveFlag, effective_min_order, max_order, emuenv.vita_fs_path, export_name);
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

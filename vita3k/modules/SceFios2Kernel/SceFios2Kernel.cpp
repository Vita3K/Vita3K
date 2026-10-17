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
#include <module/module.h>

#include "../SceAppMgr/SceAppMgr.h"

#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/functions.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2Kernel);

static constexpr SceSize FIOS_PATH_MAX = 0x400;

static int copy_fios_path_from_guest(MemState &mem, Ptr<const char> path, std::array<char, FIOS_PATH_MAX> &buffer, const char *export_name) {
    if (!path)
        return 0;
    for (size_t offset = 0; offset < buffer.size();) {
        const uint64_t address = static_cast<uint64_t>(path.address()) + offset;
        if (address > std::numeric_limits<Address>::max())
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        const auto guest_address = static_cast<Address>(address);
        const auto count = static_cast<uint32_t>(std::min<size_t>(buffer.size() - offset, GUEST_PAGE_SIZE - (guest_address % GUEST_PAGE_SIZE)));
        if (!read_guest_memory(mem, guest_address, buffer.data() + offset, count)) {
            LOG_ERROR("{}: invalid guest FIOS path at {}", export_name, log_hex(address));
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        }
        if (std::memchr(buffer.data() + offset, '\0', count))
            return 0;
        offset += count;
    }
    LOG_ERROR("{}: guest FIOS path exceeds {} bytes", export_name, buffer.size() - 1);
    return SCE_KERNEL_ERROR_NO_MEMORY;
}

// The original syscall's undocumented fields are assumed to match the 02 layout.
struct FiosOverlayListArgs {
    Ptr<SceUID> out_ids;
    SceSize max_ids;
    Ptr<SceSize> actual_ids;
    SceSize out_ids_buffer_size;
    SceUInt32 reserved[2];
};

static_assert(sizeof(FiosOverlayListArgs) == 0x18);

struct FiosOverlayResolveSyncArgs {
    Ptr<char> outPath;
    SceSize maxPath;
    int reserved;
    SceSize outPathSize;
    SceUInt32 reserved2[2];
};

static_assert(sizeof(FiosOverlayResolveSyncArgs) == 0x18);

struct sceFiosKernelOverlayResolveWithRangeSync_opt {
    Ptr<char> pOutPath;
    SceSize maxPath;
    uint8_t loOrderFilter;
    uint8_t hiOrderFilter;
    char reserved1;
    char reserved2;
    int reserved3;
    SceSize outPathSize;
    int reserved5;
    int reserved6;
};
static_assert(sizeof(sceFiosKernelOverlayResolveWithRangeSync_opt) == 0x1C);

static int get_overlay_target(EmuEnvState &emuenv, MemState &mem, IOState &caller_io, SceUID requested_pid, IOState *&target_io, SceUID &target_pid, bool &privileged) {
    const auto caller = emuenv.kernel.get_process_identity(mem);
    if (!caller)
        return SCE_KERNEL_ERROR_ERROR;

    privileged = caller->is_firmware_app();
    target_pid = requested_pid == PSP2_KERNEL_PROCESS_ID_SELF ? caller->pid : requested_pid;
    if (target_pid == -1) {
        if (!privileged)
            return SCE_FIOS_ERROR_ACCESS;
        target_io = &caller_io;
        return 0;
    }
    if (target_pid != caller->pid && !privileged)
        return SCE_FIOS_ERROR_ACCESS;

    target_io = target_pid == caller->pid ? &caller_io : find_process_io_by_pid(emuenv, target_pid);
    return target_io ? 0 : SCE_KERNEL_ERROR_INVALID_PID;
}

static bool overlay_accessible(const ProcessIdentity &caller, SceUID target_pid, const FiosOverlay &overlay) {
    return caller.is_firmware_app()
        || (target_pid == caller.pid && overlay.process_id == caller.pid && static_cast<int8_t>(overlay.order) >= 0);
}

static int copy_overlay_from_guest(MemState &mem, Ptr<const SceFiosProcessOverlay> guest_overlay, SceFiosProcessOverlay &overlay) {
    if (!guest_overlay)
        return SCE_FIOS_ERROR_BAD_PTR;
    if (!read_guest_memory(mem, guest_overlay.address(), &overlay, sizeof(overlay)))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    return 0;
}

static bool fios_path_is_drive(std::string_view path) {
    for (size_t index = 0; index < path.size(); ++index) {
        const char character = path[index];
        const char lowercase = character | 0x20;
        if (!((lowercase >= 'a' && lowercase <= 'z') || (character >= '0' && character <= '9')))
            return false;
        if (index + 1 < path.size() && path[index + 1] == ':')
            return index + 2 == path.size()
                || (index + 3 == path.size() && (path[index + 2] == '.' || path[index + 2] == '/'));
    }
    return false;
}

static int validate_overlay(SceFiosProcessOverlay &overlay) {
    if (overlay.type > SCE_FIOS_OVERLAY_TYPE_WRITABLE)
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    const auto dst_end = static_cast<const char *>(std::memchr(overlay.dst, '\0', sizeof(overlay.dst)));
    const auto src_end = static_cast<const char *>(std::memchr(overlay.src, '\0', sizeof(overlay.src)));
    if (!dst_end || !src_end)
        return SCE_FIOS_ERROR_PATH_TOO_LONG;
    overlay.dst_size = static_cast<int16_t>(dst_end - overlay.dst);
    overlay.src_size = static_cast<int16_t>(src_end - overlay.src);
    return 0;
}

static SceUID add_overlay_locked(IOState &io, const SceFiosProcessOverlay &input, SceUID pid) {
    SceFiosProcessOverlay overlay = input;
    overlay.process_id = pid;
    return create_overlay_locked(io, &overlay);
}

static SceUID add_global_overlay_locked(FiosOverlayStore &store, const SceFiosProcessOverlay &input) {
    SceFiosProcessOverlay overlay = input;
    overlay.process_id = -1;
    return create_global_overlay_locked(store, &overlay);
}

static int get_overlay_info(std::vector<FiosOverlay> &overlays, std::mutex &mutex, SceUID target_pid, SceUID id, const ProcessIdentity &caller, SceFiosProcessOverlay &result) {
    const std::lock_guard lock(mutex);
    const auto found = std::find_if(overlays.begin(), overlays.end(), [id](const FiosOverlay &overlay) { return overlay.id == id; });
    if (found == overlays.end() || (target_pid != -1 && !overlay_accessible(caller, target_pid, *found)))
        return SCE_FIOS_ERROR_BAD_OVERLAY;

    result = {};
    result.type = found->type;
    result.order = found->order;
    result.src_size = static_cast<int16_t>(found->src.size());
    result.dst_size = static_cast<int16_t>(found->dst.size());
    result.process_id = found->process_id;
    std::memcpy(result.dst, found->dst.c_str(), found->dst.size() + 1);
    std::memcpy(result.src, found->src.c_str(), found->src.size() + 1);
    return 0;
}

static int remove_overlay(std::vector<FiosOverlay> &overlays, std::mutex &mutex, SceUID target_pid, SceUID id, const ProcessIdentity &caller) {
    const std::lock_guard lock(mutex);
    const auto found = std::find_if(overlays.begin(), overlays.end(), [id](const FiosOverlay &overlay) { return overlay.id == id; });
    if (found == overlays.end() || (target_pid != -1 && !overlay_accessible(caller, target_pid, *found)))
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    overlays.erase(found);
    return 0;
}

EXPORT(int, _sceFiosKernelOverlayAdd, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, -1, pOverlay, pOutID);
}

EXPORT(int, _sceFiosKernelOverlayAddForProcess, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    TRACY_FUNC(_sceFiosKernelOverlayAddForProcess, pid, pOverlay, pOutID);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    SceFiosProcessOverlay input{};
    const int copy_result = copy_overlay_from_guest(mem, pOverlay, input);
    if (copy_result < 0)
        return RET_ERROR(copy_result);
    if (!pOutID)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);

    SceUID id = 0;
    int result = 0;
    IOState *target_io = nullptr;
    SceUID target_pid = 0;
    bool privileged = false;
    result = get_overlay_target(emuenv, mem, *context->io, pid, target_io, target_pid, privileged);
    if (result == 0 && !privileged) {
        const auto dst_end = static_cast<const char *>(std::memchr(input.dst, '\0', sizeof(input.dst)));
        if (!dst_end)
            result = SCE_FIOS_ERROR_PATH_TOO_LONG;
        else if (fios_path_is_drive(std::string_view(input.dst, static_cast<size_t>(dst_end - input.dst))))
            result = SCE_FIOS_ERROR_BAD_PATH;
        else if (static_cast<int8_t>(input.order) < 0)
            result = SCE_FIOS_ERROR_ACCESS;
    }
    if (result == 0)
        result = validate_overlay(input);
    if (result == 0) {
        if (result == 0 && target_pid == -1) {
            auto store = context->io->global_fios_overlays;
            std::lock_guard lock(store->mutex);
            const auto user_overlays = std::count_if(store->overlays.begin(), store->overlays.end(), [](const FiosOverlay &overlay) { return static_cast<int8_t>(overlay.order) >= 0; });
            if (static_cast<int8_t>(input.order) >= 0 && user_overlays >= SCE_FIOS_OVERLAY_MAX_OVERLAYS)
                result = SCE_FIOS_ERROR_TOO_MANY_OVERLAYS;
            else
                id = add_global_overlay_locked(*store, input);
        } else if (result == 0) {
            std::scoped_lock lock(target_io->overlay_mutex, target_io->global_fios_overlays->mutex);
            if (std::string_view(input.dst).starts_with("gp") && input.src[0] != '\0' && !target_io->manual_repatch_source.empty()) {
                SceFiosProcessOverlay manual_overlay{};
                manual_overlay.type = SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT;
                manual_overlay.order = 0x85;
                manual_overlay.process_id = target_pid;
                if (target_io->manual_repatch_source.size() < sizeof(manual_overlay.src)
                    && std::strlen(input.src) < sizeof(manual_overlay.dst)) {
                    std::strcpy(manual_overlay.dst, input.src);
                    std::strcpy(manual_overlay.src, target_io->manual_repatch_source.c_str());
                    if (validate_overlay(manual_overlay) < 0) {
                        LOG_WARN("{}: ignoring invalid MANU_PATH rePatch overlay", export_name);
                    } else {
                        std::erase_if(target_io->overlays, [&](const FiosOverlay &overlay) {
                            return overlay.id == target_io->manual_repatch_overlay_id;
                        });
                        target_io->manual_repatch_overlay_id = create_overlay_locked(*target_io, &manual_overlay);
                    }
                } else {
                    LOG_WARN("{}: ignoring oversized MANU_PATH rePatch overlay", export_name);
                }
            }
            const auto user_overlays = std::count_if(target_io->overlays.begin(), target_io->overlays.end(), [](const FiosOverlay &overlay) { return static_cast<int8_t>(overlay.order) >= 0; });
            if (static_cast<int8_t>(input.order) >= 0 && user_overlays >= SCE_FIOS_OVERLAY_MAX_OVERLAYS)
                result = SCE_FIOS_ERROR_TOO_MANY_OVERLAYS;
            else
                id = add_overlay_locked(*target_io, input, target_pid);
        }
    }
    if (!write_guest_memory(mem, pOutID.address(), &id, sizeof(id)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result < 0 ? RET_ERROR(result) : result;
}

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

EXPORT(int, _sceFiosKernelOverlayGetInfo, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    TRACY_FUNC(_sceFiosKernelOverlayGetInfo, id, pOutOverlay);
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, -1, id, pOutOverlay);
}

EXPORT(int, _sceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    TRACY_FUNC(_sceFiosKernelOverlayGetInfoForProcess, pid, id, pOutOverlay);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState *target_io = nullptr;
    SceUID target_pid = 0;
    bool privileged = false;
    int result = get_overlay_target(emuenv, mem, *context->io, pid, target_io, target_pid, privileged);
    SceFiosProcessOverlay output{};
    if (result == 0) {
        const auto caller = emuenv.kernel.get_process_identity(mem);
        if (!caller) {
            result = SCE_KERNEL_ERROR_ERROR;
        } else if (target_pid == -1) {
            auto store = context->io->global_fios_overlays;
            result = get_overlay_info(store->overlays, store->mutex, target_pid, id, *caller, output);
        } else {
            result = get_overlay_info(target_io->overlays, target_io->overlay_mutex, target_pid, id, *caller, output);
        }
    }
    if (pOutOverlay && !write_guest_memory(mem, pOutOverlay.address(), &output, sizeof(output)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!pOutOverlay)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, _sceFiosKernelOverlayGetList, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const void> args) {
    TRACY_FUNC(_sceFiosKernelOverlayGetList, pid, min_order, max_order, args);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState *target_io = nullptr;
    SceUID target_pid = 0;
    bool privileged = false;
    const int target_result = get_overlay_target(emuenv, mem, *context->io, pid, target_io, target_pid, privileged);
    if (target_result < 0)
        return RET_ERROR(target_result);
    const auto identity = emuenv.kernel.get_process_identity(mem);
    if (!identity)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const GuestMemoryRange args_range{ args.address(), sizeof(FiosOverlayListArgs) };
    const uint64_t args_pin = args ? pin_guest_memory(mem, std::span(&args_range, 1)) : 0;
    if (!args_pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    FiosOverlayListArgs options{};
    auto *options_bytes = reinterpret_cast<uint8_t *>(&options);
    for (size_t i = 0; i < sizeof(options); ++i)
        options_bytes[i] = *Ptr<const uint8_t>(args.address() + static_cast<Address>(i)).get(mem);
    unpin_guest_memory(mem, args_pin);

    constexpr SceSize max_buffer_size = 0x200;
    if (options.max_ids > max_buffer_size / sizeof(SceUID) || options.out_ids_buffer_size > max_buffer_size
        || (!options.out_ids && options.max_ids))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_SIZE);

    const std::array ranges{
        GuestMemoryRange{ options.out_ids.address(), options.out_ids ? options.out_ids_buffer_size : 0 },
        GuestMemoryRange{ options.actual_ids.address(), options.actual_ids ? static_cast<uint32_t>(sizeof(SceSize)) : 0U },
    };
    const uint64_t outputs_pin = options.out_ids || options.actual_ids ? pin_guest_memory(mem, ranges) : 0;
    if ((options.out_ids || options.actual_ids) && !outputs_pin)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::array<uint8_t, max_buffer_size> ids{};
    SceSize count = 0;
    {
        const auto store = target_pid == -1 ? context->io->global_fios_overlays : nullptr;
        const auto &overlays = store ? store->overlays : target_io->overlays;
        auto &overlay_mutex = store ? store->mutex : target_io->overlay_mutex;
        const std::lock_guard lock(overlay_mutex);
        for (const auto &overlay : overlays) {
            if (target_pid != -1 && !overlay_accessible(*identity, target_pid, overlay))
                continue;
            if (overlay.order < min_order || overlay.order > max_order)
                continue;
            if (count < options.max_ids) {
                const auto id = static_cast<uint32_t>(overlay.id);
                for (size_t i = 0; i < sizeof(id); ++i)
                    ids[count * sizeof(id) + i] = static_cast<uint8_t>(id >> (i * 8));
            }
            ++count;
        }
    }
    if (options.out_ids) {
        for (SceSize i = 0; i < options.out_ids_buffer_size; ++i)
            *Ptr<uint8_t>(options.out_ids.address() + i).get(mem) = ids[i];
    }
    if (options.actual_ids) {
        for (size_t i = 0; i < sizeof(count); ++i)
            *Ptr<uint8_t>(options.actual_ids.address() + static_cast<Address>(i)).get(mem) = static_cast<uint8_t>(count >> (i * 8));
    }
    if (outputs_pin)
        unpin_guest_memory(mem, outputs_pin);
    return 0;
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

EXPORT(int, _sceFiosKernelOverlayRemove, SceUID id) {
    TRACY_FUNC(_sceFiosKernelOverlayRemove, id);
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, -1, id);
}

EXPORT(int, _sceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id) {
    TRACY_FUNC(_sceFiosKernelOverlayRemoveForProcess, pid, id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState *target_io = nullptr;
    SceUID target_pid = 0;
    bool privileged = false;
    const int target_result = get_overlay_target(emuenv, mem, *context->io, pid, target_io, target_pid, privileged);
    if (target_result < 0)
        return RET_ERROR(target_result);
    const auto caller = emuenv.kernel.get_process_identity(mem);
    int result = SCE_KERNEL_ERROR_ERROR;
    if (caller) {
        if (target_pid == -1) {
            auto store = context->io->global_fios_overlays;
            result = remove_overlay(store->overlays, store->mutex, target_pid, id, *caller);
        } else {
            result = remove_overlay(target_io->overlays, target_io->overlay_mutex, target_pid, id, *caller);
        }
    }
    return result < 0 ? RET_ERROR(result) : result;
}

DECL_EXPORT(int, _sceFiosKernelOverlayResolveSyncForDriverWithBuffers, SceUID pid, int resolveFlag, const char *input_path, char *output_path, SceSize maxPath) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveSyncForDriverWithBuffers, pid, resolveFlag, input_path, static_cast<const void *>(output_path), maxPath);
    if (!input_path || !output_path)
        return SCE_FIOS_ERROR_BAD_PTR;
    if (maxPath > FIOS_PATH_MAX)
        return SCE_FIOS_ERROR_BAD_SIZE;
    std::memset(output_path, 0, maxPath);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    IOState *target_io = pid == PSP2_KERNEL_PROCESS_ID_SELF ? context->io : find_process_io_by_pid(emuenv, pid);
    if (!target_io) {
        LOG_ERROR("{}: no IO state for process {}", export_name, pid);
        return SCE_KERNEL_ERROR_INVALID_PID;
    }
    if (resolveFlag != 0 && resolveFlag != 1)
        return SCE_FIOS_ERROR_BAD_RESOLVE_TYPE;
    SceUInt32 min_order = 0;
    {
        const std::lock_guard lock(context->io->overlay_mutex);
        if (context->io->fios_overlay_disabled_threads.contains(thread_id))
            min_order = 0x80;
    }
    const std::string resolved = resolve_path(*target_io, input_path, emuenv.vita_fs_path, resolveFlag == 1, min_order, 0xFF);
    if (resolved.size() >= maxPath)
        return SCE_FIOS_ERROR_PATH_TOO_LONG;
    std::memcpy(output_path, resolved.c_str(), resolved.size() + 1);
    return 0;
}

DECL_EXPORT(int, _sceFiosKernelOverlayResolveSyncForDriver, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceSize maxPath) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveSyncForDriver, pid, resolveFlag, pInPath, pOutPath.address(), maxPath);
    if (!pInPath || !pOutPath)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    if (maxPath > FIOS_PATH_MAX)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_SIZE);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    IOState *target_io = pid == PSP2_KERNEL_PROCESS_ID_SELF ? context->io : find_process_io_by_pid(emuenv, pid);
    if (!target_io) {
        LOG_ERROR("{}: no IO state for process {}", export_name, pid);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    }
    if (resolveFlag != 0 && resolveFlag != 1)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_RESOLVE_TYPE);
    std::array<char, FIOS_PATH_MAX> input_path{};
    const int copy_result = copy_fios_path_from_guest(context->thread->cpu->mem, pInPath, input_path, export_name);
    if (copy_result < 0)
        return RET_ERROR(copy_result);
    std::array<char, FIOS_PATH_MAX> output_path{};
    const int result = CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriverWithBuffers, pid, resolveFlag, input_path.data(), output_path.data(), maxPath);
    if (result < 0)
        return RET_ERROR(result);
    if (!write_guest_memory(context->thread->cpu->mem, pOutPath.address(), output_path.data(), maxPath))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result;
}

EXPORT(int, _sceFiosKernelOverlayResolveSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveSync, pid, resolveFlag, pInPath, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    FiosOverlayResolveSyncArgs options{};
    if (!opt || !read_guest_memory(context->thread->cpu->mem, opt.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    MemState &mem = context->thread->cpu->mem;
    std::array<char, FIOS_PATH_MAX> input_path{};
    const int copy_result = copy_fios_path_from_guest(mem, pInPath, input_path, export_name);
    if (copy_result < 0)
        return RET_ERROR(copy_result);
    const char *kernel_input_path = pInPath ? input_path.data() : nullptr;
    if (!options.outPath) {
        const int result = CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriverWithBuffers, pid, resolveFlag, kernel_input_path, nullptr, options.maxPath);
        return result < 0 ? RET_ERROR(result) : result;
    }
    if (options.outPathSize > FIOS_PATH_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    std::array<char, FIOS_PATH_MAX> output_path{};
    const int result = CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriverWithBuffers, pid, resolveFlag, kernel_input_path, output_path.data(), options.maxPath);
    if (!write_guest_memory(mem, options.outPath.address(), output_path.data(), options.outPathSize))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, _sceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    TRACY_FUNC(_sceFiosKernelOverlayResolveWithRangeSync, pid, resolveFlag, pInPath, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState *target_io = pid == PSP2_KERNEL_PROCESS_ID_SELF ? context->io : find_process_io_by_pid(emuenv, pid);
    if (!target_io) {
        LOG_ERROR("{}: no IO state for process {}", export_name, pid);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    }
    sceFiosKernelOverlayResolveWithRangeSync_opt options{};
    if (!opt || !read_guest_memory(mem, opt.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceUInt32 min_order = options.loOrderFilter;
    {
        const std::lock_guard lock(context->io->overlay_mutex);
        if (context->io->fios_overlay_disabled_threads.contains(thread_id))
            min_order = 0x80;
    }
    if (resolveFlag != 0 && resolveFlag != 1)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_RESOLVE_TYPE);
    if (options.outPathSize > FIOS_PATH_MAX)
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    std::array<char, FIOS_PATH_MAX> output_path{};
    int result = SCE_FIOS_ERROR_BAD_PTR;
    if (options.pOutPath) {
        std::array<char, FIOS_PATH_MAX> input_path{};
        result = copy_fios_path_from_guest(mem, pInPath, input_path, export_name);
        if (result == 0) {
            const char *path = pInPath ? input_path.data() : nullptr;
            if (!path) {
                result = SCE_FIOS_ERROR_BAD_PTR;
            } else {
                const std::string resolved = resolve_path(*target_io, path, emuenv.vita_fs_path, resolveFlag == 1, min_order, options.hiOrderFilter);
                if (options.maxPath > FIOS_PATH_MAX)
                    result = SCE_FIOS_ERROR_BAD_SIZE;
                else if (resolved.size() >= options.maxPath)
                    result = SCE_FIOS_ERROR_PATH_TOO_LONG;
                else
                    std::memcpy(output_path.data(), resolved.c_str(), resolved.size() + 1);
            }
        }
    }
    if (options.pOutPath && options.outPathSize && !write_guest_memory(mem, options.pOutPath.address(), output_path.data(), options.outPathSize))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, _sceFiosKernelOverlayThreadIsDisabled) {
    TRACY_FUNC(_sceFiosKernelOverlayThreadIsDisabled);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const std::lock_guard lock(context->io->overlay_mutex);
    return context->io->fios_overlay_disabled_threads.contains(thread_id) ? 1 : 0;
}

EXPORT(int, _sceFiosKernelOverlayThreadSetDisabled, int disabled) {
    TRACY_FUNC(_sceFiosKernelOverlayThreadSetDisabled, disabled);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const std::lock_guard lock(context->io->overlay_mutex);
    if (disabled)
        context->io->fios_overlay_disabled_threads.insert(thread_id);
    else
        context->io->fios_overlay_disabled_threads.erase(thread_id);
    return 0;
}

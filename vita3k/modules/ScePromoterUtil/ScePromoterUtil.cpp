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

#include "../../archive.h"
#include <appmgr/functions.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <module/guest_printf.h>
#include <modules/module_parent.h>
#include <packages/sfo.h>
#include <util/fs.h>

#include <array>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>

namespace {

enum PromoterUtilityError : int32_t {
    PROMOTER_UTIL_ERROR_PARAM = -2136014705,
    PROMOTER_UTIL_ERROR_BUSY = -2136014815,
};

struct PromoterUtilityState {
    std::mutex mutex;
    bool initialized = false;
    int state = 0;
    int result = 0;
    std::shared_future<void> task;
};

static std::shared_ptr<PromoterUtilityState> get_promoter_state(EmuEnvState &emuenv, MemState &mem) {
    auto *store = emuenv.kernel.get_process_object_store(mem);
    return store ? store->get_or_create<PromoterUtilityState>() : nullptr;
}

static int copy_promoter_state(EmuEnvState &emuenv, const MemState &mem, Ptr<int> output, int value, const char *export_name) {
    if (!output)
        return RET_ERROR(PROMOTER_UTIL_ERROR_PARAM);
    if (emuenv.kernel.is_read_only_module_range(mem, output.address(), sizeof(value))
        || !copy_to_guest(mem, output.address(), &value, sizeof(value)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

static std::optional<std::string> copy_guest_path(const MemState &mem, Ptr<const char> path) {
    if (!path)
        return std::nullopt;

    std::array<char, 0x7F> buffer{};
    const int length = strncpy_from_guest(mem, buffer.data(), path.address(), buffer.size());
    if (length < 0 || static_cast<size_t>(length) == buffer.size())
        return std::nullopt;
    return std::string(buffer.data(), static_cast<size_t>(length));
}

static std::optional<fs::path> resolve_package_path(EmuEnvState &emuenv, IOState &io, const std::string &path) {
    const auto resolved_path = resolve_path(io, path.c_str(), emuenv.vita_fs_path);
    auto source_device = device::get_device(resolved_path);
    if (source_device == VitaIoDevice::_INVALID)
        return std::nullopt;

    const auto translated_path = translate_path(resolved_path.c_str(), source_device, io.device_paths);
    if (translated_path.empty())
        return std::nullopt;

    const auto source_path = device::construct_emulated_path(source_device, fs_utils::utf8_to_path(translated_path),
        emuenv.vita_fs_path, io.redirect_stdio);
    std::error_code error;
    if (!fs::is_directory(source_path, error) || error)
        return std::nullopt;
    return source_path;
}

static int install_promoter_package(EmuEnvState &emuenv, const fs::path &source_path) {
    sfo::SfoAppInfo app_info;
    if (!install_content(emuenv, source_path, app_info)) {
        LOG_ERROR("Failed to promote package directory '{}'", fs_utils::path_to_utf8(source_path));
        return SCE_ERROR_ERRNO_EIO;
    }

    std::error_code error;
    fs_utils::remove_tree(source_path, error);
    if (error) {
        LOG_ERROR("Failed to remove promoted package directory '{}': {}", fs_utils::path_to_utf8(source_path), error.message());
        return SCE_ERROR_ERRNO_EIO;
    }
    return 0;
}

} // namespace

EXPORT(int, scePromoterUtilityCheckExist) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityDeletePkg) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityExit) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto state = get_promoter_state(emuenv, context->thread->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    state->initialized = false;
    return 0;
}

EXPORT(int, scePromoterUtilityGetResult, Ptr<int> result) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto state = get_promoter_state(emuenv, context->thread->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    int value;
    {
        const std::lock_guard lock(state->mutex);
        if (!state->initialized)
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
        if (state->state != 0)
            return RET_ERROR(PROMOTER_UTIL_ERROR_BUSY);
        value = state->result;
    }
    return copy_promoter_state(emuenv, context->thread->cpu->mem, result, value, export_name);
}

EXPORT(int, scePromoterUtilityGetSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityGetState, Ptr<int> output_state) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto state = get_promoter_state(emuenv, context->thread->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    int value;
    {
        const std::lock_guard lock(state->mutex);
        if (!state->initialized)
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
        value = state->state;
    }
    return copy_promoter_state(emuenv, context->thread->cpu->mem, output_state, value, export_name);
}

EXPORT(int, scePromoterUtilityInit) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto state = get_promoter_state(emuenv, context->thread->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
    const std::lock_guard lock(state->mutex);
    if (state->state != 0)
        return RET_ERROR(PROMOTER_UTIL_ERROR_BUSY);
    state->initialized = true;
    state->result = 0;
    return 0;
}

EXPORT(int, scePromoterUtilityPromoteImport) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityPromotePkg, Ptr<const char> path, int sync) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto state = get_promoter_state(emuenv, context->thread->cpu->mem);
    if (!state)
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);

    const auto guest_path = copy_guest_path(context->thread->cpu->mem, path);
    if (!guest_path)
        return RET_ERROR(PROMOTER_UTIL_ERROR_PARAM);
    const auto source_path = resolve_package_path(emuenv, *context->io, *guest_path);
    if (!source_path)
        return RET_ERROR(PROMOTER_UTIL_ERROR_PARAM);

    std::shared_future<void> task;
    {
        const std::lock_guard lock(state->mutex);
        if (!state->initialized)
            return RET_ERROR(SCE_KERNEL_ERROR_NOT_INITIALIZED);
        if (state->state != 0)
            return RET_ERROR(PROMOTER_UTIL_ERROR_BUSY);

        state->state = 1;
        state->result = 0;
        const std::weak_ptr<PromoterUtilityState> weak_state = state;
        try {
            state->task = std::async(std::launch::async, [&emuenv, weak_state, source_path = *source_path] {
                int result = SCE_ERROR_ERRNO_EIO;
                try {
                    result = install_promoter_package(emuenv, source_path);
                } catch (const std::exception &error) {
                    LOG_ERROR("Promoter package installation failed for '{}': {}", fs_utils::path_to_utf8(source_path), error.what());
                }

                if (auto state = weak_state.lock()) {
                    const std::lock_guard lock(state->mutex);
                    state->result = result;
                    state->state = 0;
                }
            }).share();
            task = state->task;
        } catch (const std::system_error &error) {
            state->state = 0;
            state->result = SCE_ERROR_ERRNO_EIO;
            LOG_ERROR("Failed to start promoter installation worker: {}", error.what());
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        } catch (const std::bad_alloc &) {
            state->state = 0;
            state->result = SCE_ERROR_ERRNO_EIO;
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        }
    }

    if (sync != 0)
        task.wait();
    return 0;
}

EXPORT(int, scePromoterUtilityPromotePkgWithRif) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityRemoveSavedata) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityUpdateLiveArea) {
    return UNIMPLEMENTED();
}

EXPORT(int, scePromoterUtilityUpdateUpgradableStatus) {
    return UNIMPLEMENTED();
}

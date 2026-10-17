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
#include "../SceRtc/SceRtc.h"

#include <appmgr/functions.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <np/functions.h>
#include <np/state.h>
#include <np/trophy/context.h>
#include <regmgr/functions.h>
#include <rtc/rtc.h>
#include <util/log.h>
#include <v3kn/activity.h>

#include <array>
#include <cstdint>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNpTrophy);

using SceNpTrophyHandle = int32_t;
using SceNpTrophyID = int32_t;
using SceNpTrophyGroupId = int32_t;

enum SceNpTrophyErrorCode {
    SCE_NP_TROPHY_ERROR_UNKNOWN = 0x80551600,
    SCE_NP_TROPHY_ERROR_NOT_INITIALIZED = 0x80551601,
    SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED = 0x80551602,
    SCE_NP_TROPHY_ERROR_NO_MEMORY = 0x80551603,
    SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT = 0x80551604,
    SCE_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER = 0x80551605,
    SCE_NP_TROPHY_ERROR_EXCEEDS_MAX = 0x80551606,
    SCE_NP_TROPHY_ERROR_ABORT = 0x80551607,
    SCE_NP_TROPHY_ERROR_INVALID_HANDLE = 0x80551608,
    SCE_NP_TROPHY_ERROR_INVALID_CONTEXT = 0x80551609,
    SCE_NP_TROPHY_ERROR_INVALID_NPCOMMID = 0x8055160a,
    SCE_NP_TROPHY_ERROR_INVALID_NPCOMMSIGN = 0x8055160b,
    SCE_NP_TROPHY_ERROR_NPCOMMSIGN_VERIFICATION_FAILURE = 0x8055160c,
    SCE_NP_TROPHY_ERROR_INVALID_GROUP_ID = 0x8055160d,
    SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID = 0x8055160e,
    SCE_NP_TROPHY_ERROR_TROPHY_ALREADY_UNLOCKED = 0x8055160f,
    SCE_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK = 0x80551610,
    SCE_NP_TROPHY_ERROR_ACCOUNTID_NOT_MATCH = 0x80551611,
    SCE_NP_TROPHY_ERROR_SETUP_REQUIRED = 0x80551612,
    SCE_NP_TROPHY_ERROR_ALREADY_SETUP = 0x80551613,
    SCE_NP_TROPHY_ERROR_BROKEN_DATA = 0x80551614,
    SCE_NP_TROPHY_ERROR_INSUFFICIENT_EM_SPACE = 0x80551615,
    SCE_NP_TROPHY_ERROR_CONTEXT_ALREADY_EXISTS = 0x80551616,
    SCE_NP_TROPHY_ERROR_TRP_FILE_VERIFICATION_FAILURE = 0x80551617,
    SCE_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND = 0x80551618,
    SCE_NP_TROPHY_ERROR_TRP_FILE_NOT_FOUND = 0x80551619,
    SCE_NP_TROPHY_ERROR_INVALID_TRP_FILE_FORMAT = 0x8055161a,
    SCE_NP_TROPHY_ERROR_UNSUPPORTED_TRP_FILE = 0x8055161b,
    SCE_NP_TROPHY_ERROR_INVALID_TROPHY_CONF_FORMAT = 0x8055161c,
    SCE_NP_TROPHY_ERROR_UNSUPPORTED_TROPHY_CONF = 0x8055161d,
    SCE_NP_TROPHY_ERROR_TROPHY_NOT_UNLOCKED = 0x8055161e,
    SCE_NP_TROPHY_ERROR_UNLOCK_DENIED = 0x8055161f,
    SCE_NP_TROPHY_ERROR_INSUFFICIENT_MC_SPACE = 0x80551620,
    SCE_NP_TROPHY_ERROR_DEBUG_FAILURE = 0x80551621
};

#define SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE 128
#define SCE_NP_TROPHY_GAME_DESCR_MAX_SIZE 1024
#define SCE_NP_TROPHY_NAME_MAX_SIZE 128
#define SCE_NP_TROPHY_DESCR_MAX_SIZE 1024
#define SCE_NP_TROPHY_GROUP_TITLE_MAX_SIZE 128
#define SCE_NP_TROPHY_GROUP_DESCR_MAX_SIZE 1024

struct SceNpTrophyGameDetails {
    SceSize size;
    SceUInt32 numGroups;
    SceUInt32 numTrophies;
    SceUInt32 numPlatinum;
    SceUInt32 numGold;
    SceUInt32 numSilver;
    SceUInt32 numBronze;
    SceChar8 title[SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE];
    SceChar8 description[SCE_NP_TROPHY_GAME_DESCR_MAX_SIZE];
};

struct SceNpTrophyGameData {
    SceSize size;
    SceUInt32 unlockedTrophies;
    SceUInt32 unlockedPlatinum;
    SceUInt32 unlockedGold;
    SceUInt32 unlockedSilver;
    SceUInt32 unlockedBronze;
    SceUInt32 progressPercentage;
};

struct SceNpTrophyGroupDetails {
    SceSize size;
    SceNpTrophyGroupId groupId;
    SceUInt32 numTrophies;
    SceUInt32 numPlatinum;
    SceUInt32 numGold;
    SceUInt32 numSilver;
    SceUInt32 numBronze;
    SceChar8 title[SCE_NP_TROPHY_GROUP_TITLE_MAX_SIZE];
    SceChar8 description[SCE_NP_TROPHY_GROUP_DESCR_MAX_SIZE];
};

struct SceNpTrophyGroupData {
    SceSize size;
    SceNpTrophyGroupId groupId;
    SceUInt32 unlockedTrophies;
    SceUInt32 unlockedPlatinum;
    SceUInt32 unlockedGold;
    SceUInt32 unlockedSilver;
    SceUInt32 unlockedBronze;
    SceUInt32 progressPercentage;
};

struct SceNpTrophyDetails {
    SceSize size;
    SceNpTrophyID trophyId;
    np::trophy::SceNpTrophyGrade trophyGrade;
    SceNpTrophyGroupId groupId;
    SceBool hidden;
    SceChar8 name[SCE_NP_TROPHY_NAME_MAX_SIZE];
    SceChar8 description[SCE_NP_TROPHY_DESCR_MAX_SIZE];
};

struct SceNpTrophyData {
    SceSize size;
    SceNpTrophyID trophyId;
    SceBool unlocked;
    SceUInt8 reserved[4];
    SceRtcTick timestamp;
};

EXPORT(int, sceNpTrophyAbortHandle) {
    TRACY_FUNC(sceNpTrophyAbortHandle);
    STUBBED("Stubbed with SCE_OK");
    return 0;
}

EXPORT(int, sceNpTrophyCreateContext, Ptr<np::trophy::ContextHandle> context, Ptr<const np::CommunicationID> comm_id,
    Ptr<void> comm_sign, const uint64_t options) {
    TRACY_FUNC(sceNpTrophyCreateContext, context, comm_id, comm_sign, options);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    MemState &mem = process->thread->cpu->mem;
    NpTrophyState *state = find_process_trophy_state(emuenv, mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    std::unique_lock lock(state->access_mutex, std::defer_lock);
    {
        ThreadHostWait wait(process->thread);
        lock.lock();
    }
    if (!state->inited) {
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    }

    if (!context)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    np::CommunicationID selected{};
    if (comm_id) {
        if (!read_guest_memory(mem, comm_id.address(), &selected, sizeof(selected)))
            return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    } else if (emuenv.kernel.is_primary_address_space(mem)) {
        selected = emuenv.np.comm_id;
    } else {
        LOG_ERROR("{}: secondary process supplied no trophy communication ID", export_name);
        return SCE_NP_TROPHY_ERROR_INVALID_NPCOMMID;
    }
    if (selected.num > 99) {
        return SCE_NP_TROPHY_ERROR_INVALID_NPCOMMID;
    }

    std::array<uint8_t, 160> comm_sign_data{};
    if (comm_sign && !read_guest_memory(mem, comm_sign.address(), comm_sign_data.data(), comm_sign_data.size()))
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    const GuestMemoryRange output{ context.address(), sizeof(np::trophy::ContextHandle) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&output, 1));
    if (!pin)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    const np::trophy::ContextHandle invalid = np::trophy::INVALID_CONTEXT_HANDLE;
    if (!write_guest_memory(mem, context.address(), &invalid, sizeof(invalid))) {
        unpin_guest_memory(mem, pin);
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    np::NpTrophyError err = np::NpTrophyError::TROPHY_ERROR_NONE;
    uint64_t account_id = 0;
    const auto account_id_info = regmgr::get_value_info(emuenv.regmgr, "/CONFIG/NP/", "account_id");
    if (!account_id_info) {
        LOG_WARN("RegMgr /CONFIG/NP/account_id is unavailable; trophy progress will use account ID 0");
    } else if (account_id_info->type != REG_TYPE_BIN || account_id_info->size != sizeof(account_id)) {
        LOG_ERROR("RegMgr /CONFIG/NP/account_id has unexpected type or size ({}, {})",
            static_cast<int>(account_id_info->type), account_id_info->size);
        unpin_guest_memory(mem, pin);
        return SCE_NP_TROPHY_ERROR_BROKEN_DATA;
    } else {
        std::array<uint8_t, sizeof(account_id)> account_id_bytes{};
        if (!regmgr::get_bin_value(emuenv.regmgr, "/CONFIG/NP/", "account_id",
                account_id_bytes.data(), static_cast<uint32_t>(account_id_bytes.size()))) {
            LOG_ERROR("Failed to read RegMgr /CONFIG/NP/account_id");
            unpin_guest_memory(mem, pin);
            return SCE_NP_TROPHY_ERROR_BROKEN_DATA;
        } else {
            for (size_t i = 0; i < account_id_bytes.size(); ++i)
                account_id |= static_cast<uint64_t>(account_id_bytes[i]) << (i * 8);
        }
    }
    const auto result = create_trophy_context(*state, process->io, emuenv.vita_fs_path, selected,
        comm_sign_data, account_id, static_cast<uint32_t>(emuenv.cfg.sys_lang), &err);
    const bool output_written = write_guest_memory(mem, context.address(), &result, sizeof(result));
    unpin_guest_memory(mem, pin);
    if (!output_written) {
        if (result != np::trophy::INVALID_CONTEXT_HANDLE)
            destroy_trophy_context(*state, result);
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }

    if (result == np::trophy::INVALID_CONTEXT_HANDLE) {
        switch (err) {
        case np::NpTrophyError::TROPHY_CONTEXT_EXIST: {
            return SCE_NP_TROPHY_ERROR_CONTEXT_ALREADY_EXISTS;
        }

        case np::NpTrophyError::TROPHY_CONTEXT_FILE_NON_EXIST: {
            return SCE_NP_TROPHY_ERROR_TRP_FILE_NOT_FOUND;
        }
        case np::NpTrophyError::TROPHY_INVALID_TRP: {
            return SCE_NP_TROPHY_ERROR_INVALID_TRP_FILE_FORMAT;
        }

        default:
            return SCE_NP_TROPHY_ERROR_ABORT;
        }
    }

    np::trophy::Context *ctx_ptr = get_trophy_context(*state, result);
    LOG_TRACE("Trophy context for {}_{:0>2d} create successfuly!", std::string(ctx_ptr->comm_id.data, 9), ctx_ptr->comm_id.num);

    return 0;
}

EXPORT(int, sceNpTrophyCreateHandle, SceNpTrophyHandle *handle) {
    TRACY_FUNC(sceNpTrophyCreateHandle, handle);
    // We don't handle "handle" for now. It's just a mechanic for async and its abortion.
    // Everything emulated here is sync :)
    STUBBED("Stubbed handle with 1");
    *handle = 1;
    return 0;
}

EXPORT(int, sceNpTrophyDestroyContext, np::trophy::ContextHandle handle) {
    TRACY_FUNC(sceNpTrophyDestroyContext, handle);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    const bool result = destroy_trophy_context(*state, handle);

    if (!result) {
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }

    return 0;
}

EXPORT(int, sceNpTrophyDestroyHandle, SceNpTrophyHandle handle) {
    TRACY_FUNC(sceNpTrophyDestroyHandle, handle);
    STUBBED("Stubbed with SCE_OK");
    return 0;
}

#define NP_TROPHY_GET_FUNCTION_STARTUP(context_handle)                           \
    const auto process = get_process_io_context(emuenv, thread_id, export_name); \
    if (!process)                                                                \
        return SCE_NP_TROPHY_ERROR_ABORT;                                        \
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);  \
    if (!state) {                                                                \
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);  \
        return SCE_NP_TROPHY_ERROR_ABORT;                                        \
    }                                                                            \
    const std::lock_guard lock(state->access_mutex);                             \
    if (!state->inited) {                                                        \
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;                              \
    }                                                                            \
    if (!size) {                                                                 \
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;                             \
    }                                                                            \
    np::trophy::Context *context = get_trophy_context(*state, context_handle);   \
    if (!context) {                                                              \
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;                              \
    }

EXPORT(int, sceNpTrophyGetGameIcon, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle,
    void *buffer, SceSize *size) {
    TRACY_FUNC(sceNpTrophyGetGameIcon, context_handle, api_handle, buffer, size);
    NP_TROPHY_GET_FUNCTION_STARTUP(context_handle)
    return context->copy_file_data_from_trophy_file("ICON0.PNG", buffer, size);
}

EXPORT(int, sceNpTrophyGetGameInfo, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle, SceNpTrophyGameDetails *details, SceNpTrophyGameData *data) {
    TRACY_FUNC(sceNpTrophyGetGameInfo, context_handle, api_handle, details, data);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (!state->inited) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_NOT_INITIALIZED);
    }

    if ((context_handle == np::trophy::INVALID_CONTEXT_HANDLE)
        || (api_handle == -1)
        || (!details && !data)
        || (details && (details->size != sizeof(SceNpTrophyGameDetails)))
        || (data && (data->size != sizeof(SceNpTrophyGameData)))) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT);
    }

    np::trophy::Context *context = get_trophy_context(*state, context_handle);
    if (!context) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_CONTEXT);
    }

    if (details) {
        details->numGroups = context->group_count;
        details->numTrophies = context->trophy_count;

        std::string name, detail;
        if (!context->get_trophy_set(name, detail))
            return RET_ERROR(SCE_NP_TROPHY_ERROR_UNSUPPORTED_TROPHY_CONF);

        memcpy(details->title, name.c_str(), name.size() + 1);
        memcpy(details->description, detail.c_str(), detail.size() + 1);

        for (uint32_t i = 0; i < context->trophy_count; i++) {
            switch (context->trophy_kinds[i]) {
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
                details->numPlatinum++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
                details->numGold++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
                details->numSilver++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
                details->numBronze++;
                break;
            default:
                break;
            }
        }
    }

    if (data) {
        data->unlockedTrophies = context->total_trophy_unlocked();

        for (uint32_t i = 0; i < context->trophy_count; i++) {
            if (context->is_trophy_unlocked(i)) {
                switch (context->trophy_kinds[i]) {
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
                    data->unlockedPlatinum++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
                    data->unlockedGold++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
                    data->unlockedSilver++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
                    data->unlockedBronze++;
                    break;
                default:
                    break;
                }
            }
        }

        data->progressPercentage = context->get_progress_percentage();
    }

    return 0;
}

EXPORT(int, sceNpTrophyGetGroupIcon) {
    TRACY_FUNC(sceNpTrophyGetGroupIcon);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpTrophyGetGroupInfo, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle, SceNpTrophyGroupId group_id, SceNpTrophyGroupDetails *details, SceNpTrophyGroupData *data) {
    TRACY_FUNC(sceNpTrophyGetGroupInfo, context_handle, api_handle, group_id, details, data);
    STUBBED("More then one default trophies group is not supported");
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (!state->inited) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_NOT_INITIALIZED);
    }

    if ((context_handle == np::trophy::INVALID_CONTEXT_HANDLE)
        || (api_handle == -1)
        || ((group_id < -1) || (group_id >= np::trophy::MAX_GROUPS))
        || (!details && !data)
        || (details && (details->size != sizeof(*details)))
        || (data && (data->size != sizeof(*data)))) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT);
    }

    np::trophy::Context *context = get_trophy_context(*state, context_handle);
    if (!context) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_CONTEXT);
    }

    if (group_id != -1) { // SCE_NP_TROPHY_BASE_GAME_GROUP_ID
        return UNIMPLEMENTED();
    }

    if (details) {
        details->groupId = group_id;
        details->numTrophies = context->trophy_count;

        std::string name, detail;
        if (!context->get_trophy_set(name, detail))
            return RET_ERROR(SCE_NP_TROPHY_ERROR_UNSUPPORTED_TROPHY_CONF);

        memcpy(details->title, name.c_str(), name.size() + 1);
        memcpy(details->description, detail.c_str(), detail.size() + 1);

        for (uint32_t i = 0; i < context->trophy_count; i++) {
            switch (context->trophy_kinds[i]) {
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
                details->numPlatinum++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
                details->numGold++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
                details->numSilver++;
                break;
            case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
                details->numBronze++;
                break;
            default:
                break;
            }
        }
    }

    if (data) {
        data->unlockedTrophies = context->total_trophy_unlocked();

        for (uint32_t i = 0; i < context->trophy_count; i++) {
            if (context->is_trophy_unlocked(i)) {
                switch (context->trophy_kinds[i]) {
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
                    data->unlockedPlatinum++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
                    data->unlockedGold++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
                    data->unlockedSilver++;
                    break;
                case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
                    data->unlockedBronze++;
                    break;
                default:
                    break;
                }
            }
        }

        data->progressPercentage = context->get_progress_percentage();
    }
    return 0;
}

EXPORT(int, sceNpTrophyGetTrophyIcon, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle,
    SceNpTrophyID trophy_id, void *buffer, SceSize *size) {
    TRACY_FUNC(sceNpTrophyGetTrophyIcon, context_handle, api_handle, trophy_id, buffer, size);
    NP_TROPHY_GET_FUNCTION_STARTUP(context_handle)

    // Trophy should only be in this region
    if (trophy_id < 0 || trophy_id >= np::trophy::MAX_TROPHIES) {
        return SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }

    // Make filename
    const std::string trophy_icon_filename = fmt::format("TROP{:0>3d}.PNG", trophy_id);
    return context->copy_file_data_from_trophy_file(trophy_icon_filename.c_str(), buffer, size);
}

EXPORT(int, sceNpTrophyGetTrophyInfo, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle, SceNpTrophyID trophy_id, SceNpTrophyDetails *details, SceNpTrophyData *data) {
    TRACY_FUNC(sceNpTrophyGetTrophyInfo, context_handle, api_handle, trophy_id, details, data);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (!state->inited) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_NOT_INITIALIZED);
    }

    if ((context_handle == np::trophy::INVALID_CONTEXT_HANDLE)
        || (api_handle == -1)
        || ((trophy_id < 0) || (trophy_id >= np::trophy::MAX_TROPHIES))
        || (!details && !data)
        || (details && (details->size != sizeof(SceNpTrophyDetails)))
        || (data && (data->size != sizeof(SceNpTrophyData)))) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT);
    }

    np::trophy::Context *context = get_trophy_context(*state, context_handle);
    if (!context) {
        return RET_ERROR(SCE_NP_TROPHY_ERROR_INVALID_CONTEXT);
    }

    if (details) {
        details->trophyId = trophy_id;
        details->trophyGrade = context->trophy_kinds[trophy_id];
        details->hidden = context->is_trophy_hidden(trophy_id);
        int32_t id = 0;
        for (uint32_t gid = 0; gid < context->group_count + 1; gid++) {
            for (uint32_t count = 0; count < context->trophy_count_by_group[gid]; count++, id++) {
                if (trophy_id == id) {
                    details->groupId = gid;
                    break;
                }
            }
        }

        std::string name, detail;
        if (!context->get_trophy_details(trophy_id, name, detail))
            return RET_ERROR(SCE_NP_TROPHY_ERROR_UNSUPPORTED_TROPHY_CONF);

        memcpy(details->name, name.c_str(), name.size() + 1);
        memcpy(details->description, detail.c_str(), detail.size() + 1);
    }

    if (data) {
        data->trophyId = trophy_id;
        data->unlocked = context->is_trophy_unlocked(trophy_id);
        data->timestamp.tick = context->unlocked_local_timestamps[trophy_id];
    }

    return 0;
}

EXPORT(int, sceNpTrophyGetTrophyUnlockState, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle,
    np::trophy::TrophyFlagArray *flag_array, uint32_t *count) {
    TRACY_FUNC(sceNpTrophyGetTrophyUnlockState, context_handle, api_handle, flag_array, count);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (!state->inited) {
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    }

    if (!flag_array || !count) {
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }

    // Get context
    np::trophy::Context *context = get_trophy_context(*state, context_handle);
    if (!context) {
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }

    *count = context->trophy_count;
    std::memcpy(flag_array, context->trophy_progress, sizeof(np::trophy::TrophyFlagArray));

    return 0;
}

EXPORT(int, sceNpTrophyInit, void *opt) {
    TRACY_FUNC(sceNpTrophyInit, opt);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (state->inited) {
        return SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED;
    }

    if (!init(*state)) {
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    }

    return 0;
}

EXPORT(int, sceNpTrophyTerm) {
    TRACY_FUNC(sceNpTrophyTerm);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const std::lock_guard lock(state->access_mutex);
    if (!state->inited) {
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    }

    if (!deinit(*state)) {
        return SCE_NP_TROPHY_ERROR_ABORT;
    }

    return 0;
}

static int do_trophy_callback(np::trophy::Context *context, SceNpTrophyID trophy_id,
    NpTrophyUnlockCallbackData &callback_data, ActivityPostStatus &status, bool load_icon) {
    if (context->trophy_kinds[trophy_id] == np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_UNKNOWN) {
        // Yes this ID is not present. So return INVALID_ID
        return SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }

    callback_data.np_com_id = fmt::format("{}_{:0>2d}", std::string(context->comm_id.data, 9), context->comm_id.num);
    callback_data.trophy_id = fmt::format("{:0>3d}", trophy_id);
    callback_data.trophy_kind = context->trophy_kinds[trophy_id];
    if (!context->get_trophy_details(trophy_id, callback_data.trophy_name, callback_data.trophy_detail)) {
        return SCE_NP_TROPHY_ERROR_UNSUPPORTED_TROPHY_CONF;
    }

    LOG_INFO("Trophy unlocked, name: {}, detail: {}, id = {}", callback_data.trophy_name, callback_data.trophy_detail, trophy_id);

    if (load_icon) {
        uint32_t buf_size = 0;
        const std::string trophy_icon_filename = fmt::format("TROP{:0>3d}.PNG", trophy_id);
        context->copy_file_data_from_trophy_file(trophy_icon_filename.c_str(), nullptr, &buf_size);
        callback_data.icon_buf.resize(buf_size);
        if (buf_size)
            context->copy_file_data_from_trophy_file(trophy_icon_filename.c_str(), callback_data.icon_buf.data(), &buf_size);
    }

    std::string status_type = "trophy_acquisition";
    if (context->is_trophy_hidden(trophy_id))
        status_type += "_hidden";
    else if (context->platinum_trophy_id == trophy_id)
        status_type += "_platinum";

    std::string grade;
    switch (callback_data.trophy_kind) {
    case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM: grade = "platinum"; break;
    case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD: grade = "gold"; break;
    case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER: grade = "silver"; break;
    case np::trophy::SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE: grade = "bronze"; break;
    default:
        LOG_ERROR("Unknown trophy grade for {}", callback_data.trophy_id);
        return SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }

    status = ActivityPostStatus{
        .type = std::move(status_type),
        .title_id = context->io->title_id,
        .trophy_activity = {
            .npcomm_id = callback_data.np_com_id,
            .id = callback_data.trophy_id,
            .grade = std::move(grade),
            .name = callback_data.trophy_name,
        },
    };
    return 0;
}

EXPORT(int, sceNpTrophyUnlockTrophy, np::trophy::ContextHandle context_handle, SceNpTrophyHandle api_handle,
    SceNpTrophyID trophy_id, SceNpTrophyID *platinum_id) {
    TRACY_FUNC(sceNpTrophyUnlockTrophy, context_handle, api_handle, trophy_id, platinum_id);
    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    std::unique_lock lock(state->access_mutex);
    if (!state->inited) {
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    }

    if (!platinum_id)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    // Trophy should only be in this region
    if (trophy_id < 0 || trophy_id >= np::trophy::MAX_TROPHIES) {
        return SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }

    // Get context
    np::trophy::Context *context = get_trophy_context(*state, context_handle);
    if (!context) {
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return SCE_NP_TROPHY_ERROR_ABORT;
    MemState &caller_mem = caller->cpu->mem;
    const Ptr<SceRtcTick> tick_ptr = alloc<SceRtcTick>(caller_mem, "NpTrophyTick");
    if (!tick_ptr)
        return SCE_NP_TROPHY_ERROR_NO_MEMORY;

    const int local_tick_result = CALL_EXPORT(_sceRtcGetCurrentTick, tick_ptr);
    if (local_tick_result < 0) {
        free(caller_mem, tick_ptr);
        LOG_ERROR("{}: failed to get local RTC tick: {:#x}", export_name, local_tick_result);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const auto *local_tick = tick_ptr.get(caller_mem);
    if (!local_tick) {
        free(caller_mem, tick_ptr);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const uint64_t unlocked_local_tick = local_tick->tick;

    const int secure_tick_result = CALL_EXPORT(ksceRtcGetCurrentSecureTick, tick_ptr);
    if (secure_tick_result < 0) {
        free(caller_mem, tick_ptr);
        LOG_ERROR("{}: failed to get secure RTC tick: {:#x}", export_name, secure_tick_result);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const auto *secure_tick = tick_ptr.get(caller_mem);
    if (!secure_tick) {
        free(caller_mem, tick_ptr);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }
    const uint64_t unlocked_secure_tick = secure_tick->tick;
    free(caller_mem, tick_ptr);

    np::NpTrophyError error;
    if (!context->unlock_trophy(trophy_id, &error, unlocked_secure_tick, unlocked_local_tick)) {
        switch (error) {
        case np::NpTrophyError::TROPHY_PLATINUM_IS_UNBREAKABLE: {
            return SCE_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK;
        }

        case np::NpTrophyError::TROPHY_ALREADY_UNLOCKED: {
            return SCE_NP_TROPHY_ERROR_TROPHY_ALREADY_UNLOCKED;
        }

        case np::NpTrophyError::TROPHY_ID_INVALID: {
            return SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
        }

        default:
            return SCE_NP_TROPHY_ERROR_ABORT;
        }
    }

    if ((context->platinum_trophy_id != np::SCE_NP_TROPHY_INVALID_TROPHY_ID) && (context->total_trophy_unlocked() == (context->trophy_count - 1))) {
        // Force unlock platinum trophy
        if (!context->unlock_trophy(context->platinum_trophy_id, &error,
                unlocked_secure_tick, unlocked_local_tick, true))
            return SCE_NP_TROPHY_ERROR_ABORT;
        *platinum_id = context->platinum_trophy_id;
    } else
        *platinum_id = np::SCE_NP_TROPHY_INVALID_TROPHY_ID;

    std::vector<NpTrophyUnlockCallback> callbacks;
    {
        const std::lock_guard callback_lock(emuenv.np.trophy_state.callback_mutex);
        callbacks = emuenv.np.trophy_state.trophy_unlock_callbacks;
    }
    std::array<NpTrophyUnlockCallbackData, 2> callback_data{};
    std::array<ActivityPostStatus, 2> status{};
    const int err = do_trophy_callback(context, trophy_id, callback_data[0], status[0], !callbacks.empty());
    if (err < 0)
        return err;
    size_t count = 1;
    if (*platinum_id != np::SCE_NP_TROPHY_INVALID_TROPHY_ID
        && do_trophy_callback(context, context->platinum_trophy_id, callback_data[1], status[1], !callbacks.empty()) == 0)
        count = 2;
    lock.unlock();
    for (size_t i = 0; i < count; ++i) {
        for (auto &callback : callbacks)
            callback(callback_data[i]);
        v3kn::create_and_post_activity_status(emuenv, status[i]);
    }

    return 0;
}

EXPORT(int, SceNpTrophy_17FB1D9E, Ptr<SceInt32> session) {
    TRACY_FUNC(SceNpTrophy_17FB1D9E, session.address());
    if (!session)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    auto *state = find_process_trophy_state(emuenv, process->thread->cpu->mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }

    const std::lock_guard lock(state->access_mutex);
    constexpr SceInt32 synchronous_session_handle = 1;
    if (!write_guest_memory(process->thread->cpu->mem, session.address(), &synchronous_session_handle, sizeof(synchronous_session_handle)))
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    return 0;
}

EXPORT(int, SceNpTrophy_62E37599, SceInt32 session, SceUInt32 title, np::trophy::ContextHandle context_handle,
    Ptr<SceInt32> status) {
    TRACY_FUNC(SceNpTrophy_62E37599, session, title, context_handle, status.address());
    if (status.address() == 0)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    MemState &mem = process->thread->cpu->mem;
    auto *state = find_process_trophy_state(emuenv, mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }

    const std::lock_guard lock(state->access_mutex);
    if (!state->inited)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (session != 1 || title != 1)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;
    if (!get_trophy_context(*state, context_handle))
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    constexpr SceInt32 initial_install_state = 1;
    if (!write_guest_memory(mem, status.address(), &initial_install_state, sizeof(initial_install_state)))
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    return 0;
}

EXPORT(int, SceNpTrophy_D70DAFA7, SceInt32 session, SceUInt32 arg1, SceUInt32 arg2, SceUInt32 arg3,
    SceUInt32 arg4, SceUInt32 arg5, Ptr<SceUInt32> title) {
    TRACY_FUNC(SceNpTrophy_D70DAFA7, session, arg1, arg2, arg3, arg4, arg5, title.address());
    if (title.address() == 0)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return SCE_NP_TROPHY_ERROR_ABORT;
    MemState &mem = process->thread->cpu->mem;
    auto *state = find_process_trophy_state(emuenv, mem);
    if (!state) {
        LOG_ERROR("{}: no trophy state for thread {}", export_name, thread_id);
        return SCE_NP_TROPHY_ERROR_ABORT;
    }

    const std::lock_guard lock(state->access_mutex);
    if (!state->inited)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (session != 1)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;

    constexpr SceUInt32 synchronous_title_handle = 1;
    if (!write_guest_memory(mem, title.address(), &synchronous_title_handle, sizeof(synchronous_title_handle)))
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    return 0;
}

EXPORT(int, SceNpTrophy_97D19AB6, SceUInt32 title) {
    TRACY_FUNC(SceNpTrophy_97D19AB6, title);
    if (title != 1)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;
    return 0;
}

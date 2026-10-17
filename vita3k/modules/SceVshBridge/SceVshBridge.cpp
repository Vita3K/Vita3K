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

#include <emuenv/state.h>
#include <io/io.h>
#include <io/state.h>
#include <kernel/aimgr.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <pfsmgr/functions.h>

#include <array>
#include <limits>
#include <stdexcept>
#include <string>

#include "../SceAppMgr/SceAppMgr.h"
#include "../SceDisplay/SceDisplay.h"
#include "../SceIofilemgr/SceIofilemgrForDriver.h"
#include "../SceKernelModulemgr/SceModulemgr.h"
#include "../ScePower/ScePower.h"
#include "../SceRtc/SceRtc.h"
#include "../SceSblACMgr/SceSblACMgrForDriver.h"
#include "../SceSblACMgr/SceSblACMgrForKernel.h"
#include "../SceSblSsMgr/SceSblSsMgrForDriver.h"
#include "../SceSysmem/SceSysmemForDriver.h"
#include "../SceSysmem/SceSysrootForDriver.h"

#include <appmgr/functions.h>
#include <modules/system_version.h>

struct VshSyscallSizeArgs {
    SceSize size;
    SceUInt32 reserved;
};

static_assert(sizeof(VshSyscallSizeArgs) == 8);

struct IoErrorEventInfo {
    SceInt32 mount_id;
    SceInt32 error;
    std::array<SceUInt32, 2> reserved0;
    SceInt32 detail;
    std::array<SceUInt32, 2> reserved1;
};

static_assert(sizeof(IoErrorEventInfo) == 0x1C);

std::mutex vsh_appmgr_queue_mutex;
std::array<SceUInt8, 0x700> vsh_appmgr_bgdl_queue_items{};

bool read_vsh_syscall_size_args(MemState &mem, Ptr<const void> user_args, VshSyscallSizeArgs &args) {
    return user_args && is_valid_addr_len(mem, user_args.address(), sizeof(args))
        && read_guest_memory(mem, user_args.address(), &args, sizeof(args));
}

TRACY_MODULE_NAME(SceVshBridge);

EXPORT(int, vshSblGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info) {
    TRACY_FUNC(vshSblGetSystemSwVersion, info.address());
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    const int is_system_program = CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0);
    if (is_system_program != 1) {
        const auto identity = emuenv.kernel.get_process_identity(mem);
        const std::string app_path = identity ? identity->app_path : "<unregistered>";
        LOG_WARN("vshSblGetSystemSwVersion denied for process {} ('{}'): IsSystemProgram returned {}",
            identity ? identity->pid : 0, app_path, is_system_program);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    if (!info)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    if (!is_valid_addr_len(mem, info.address(), sizeof(SceKernelSystemSwVersion)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceSize info_size = 0;
    if (!read_guest_memory(mem, info.address(), &info_size, sizeof(info_size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (info_size != sizeof(SceKernelSystemSwVersion))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);

    SceKernelSystemSwVersion result{};
    result.size = sizeof(result);
    result.version = get_installed_system_version(emuenv.vita_fs_path);
    const auto version_string = format_system_version(result.version);
    std::memcpy(result.versionString, version_string.c_str(), version_string.size() + 1);
    if (!write_guest_memory(mem, info.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return SCE_KERNEL_OK;
}

EXPORT(int, _vshAppMgrAcInstGetAcdirParam, Ptr<SceUInt32> acdir_param, Ptr<const void> user_args) {
    TRACY_FUNC(_vshAppMgrAcInstGetAcdirParam, acdir_param, user_args);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!acdir_param)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    VshSyscallSizeArgs args{};
    MemState &mem = caller->cpu->mem;
    if (!read_vsh_syscall_size_args(mem, user_args, args))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (args.size < sizeof(SceUInt32) || args.size > 0x20)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!is_valid_addr_len(mem, acdir_param.address(), sizeof(SceUInt32)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const SceUInt32 value = 0;
    if (!write_guest_memory(mem, acdir_param.address(), &value, sizeof(value)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, _vshAppMgrBgdlSetQueueStatus, Ptr<const void> queue_items) {
    TRACY_FUNC(_vshAppMgrBgdlSetQueueStatus, queue_items);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!queue_items || !is_valid_addr_len(mem, queue_items.address(), vsh_appmgr_bgdl_queue_items.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    std::array<SceUInt8, 0x700> queue_status{};
    if (!read_guest_memory(mem, queue_items.address(), queue_status.data(), queue_status.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    {
        std::lock_guard lock(vsh_appmgr_queue_mutex);
        vsh_appmgr_bgdl_queue_items = queue_status;
    }
    return 0;
}

EXPORT(int, _vshAppMgrCheckPfsMounted) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrCloudDataCreateHeader, Ptr<const void> a, SceInt32 b, Ptr<const void> c, Ptr<void> header) {
    TRACY_FUNC(_vshAppMgrCloudDataCreateHeader, a, b, c, header);
    return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
}

EXPORT(int, _vshAppMgrCloudDataDstCreateMount) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrCloudDataGetMcId, SceInt32 app_id, Ptr<SceUInt64> mc_id) {
    TRACY_FUNC(_vshAppMgrCloudDataGetMcId, app_id, mc_id.address());
    if (!mc_id)
        return RET_ERROR(SCE_APPMGR_ERROR_NULL_POINTER);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceUInt64 unset_mc_id = 0;
    if (!write_guest_memory(caller->cpu->mem, mc_id.address(), &unset_mc_id, sizeof(unset_mc_id)))
        return RET_ERROR(SCE_APPMGR_ERROR_INVALID_POINTER);
    return 0;
}

EXPORT(int, _vshAppMgrCloudDataSetMcId) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrCloudDataSetupKey) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrCloudDataSrcMount) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrCloudDataVerifyHeader) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrFakeSaveDataCreateMount) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrIsExclusiveProcessRunning) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrLocalBackupGetOfflineId) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrLocalBackupVerifyOfflineHeader) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrRegisterPath) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrSaveDataLocalBackupTargetGetList) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrSaveDataLocalBackupTargetRemoveItem) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrSaveDataNotifyBackupFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshAppMgrSystemParamDateTimeSetConf, Ptr<const uint8_t> conf) {
    TRACY_FUNC(_vshAppMgrSystemParamDateTimeSetConf, conf);
    if (!conf)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto identity = emuenv.kernel.get_process_identity(thread->cpu->mem);
    if (!identity || !identity->is_firmware_app())
        return static_cast<SceInt32>(0x80010058U);

    std::array<uint8_t, 0x14> conf_copy{};
    for (size_t i = 0; i < conf_copy.size(); ++i) {
        const Address address = conf.address() + static_cast<Address>(i);
        if (address < conf.address() || !is_valid_addr(thread->cpu->mem, address))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        conf_copy[i] = *Ptr<const uint8_t>(address).get(thread->cpu->mem);
    }
    {
        std::lock_guard lock(emuenv.appmgr_date_time_conf_mutex);
        emuenv.appmgr_date_time_conf = conf_copy;
    }
    return 0;
}

EXPORT(int, _vshAppMgrUpdateRifInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafCreateIv) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafHeaderFinal) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafHeaderTransform) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafSegmentFinal) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafSegmentInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCafSegmentTransform) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshCoredumpCreateDump) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshDisplayGetActualViewportConf) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshDisplaySetViewportConf) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshEventLogPut) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshIdStorageCreateAtomicLeaves) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshIoChstat) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshIoDread) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshIoGetstat) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshIoMount) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshKernelGetCompiledSdkVersionByPid, SceUID pid, Ptr<SceUInt32> out_sdk_version) {
    TRACY_FUNC(_vshKernelGetCompiledSdkVersionByPid, pid, out_sdk_version);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);

    MemState &caller_mem = caller->cpu->mem;
    MemState *target_mem = pid == 0 ? &caller_mem : find_process_mem_by_pid(emuenv, pid);
    if (!target_mem)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
    if (!out_sdk_version || !is_valid_addr_len(caller_mem, out_sdk_version.address(), sizeof(SceUInt32)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceProcessParam copied_param{};
    const auto process_param_ptr = emuenv.kernel.get_process_param(*target_mem);
    const SceProcessParam *process_param = process_param_ptr.get(*target_mem);
    if (!emuenv.kernel.is_primary_address_space(*target_mem) && process_param_ptr) {
        const GuestMemoryRange range{ process_param_ptr.address(), sizeof(copied_param) };
        if (!module::read_pinned_guest_memory(*target_mem, range, [&] {
                auto *bytes = reinterpret_cast<uint8_t *>(&copied_param);
                for (size_t i = 0; i < sizeof(copied_param); ++i)
                    bytes[i] = *Ptr<const uint8_t>(range.address + static_cast<Address>(i)).get(*target_mem);
            }))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        process_param = &copied_param;
    }

    const SceUInt32 sdk_version = process_param && process_param->magic == '2PSP' && process_param->version != 0
        ? process_param->fw_version
        : 0;
    if (!write_guest_memory(caller_mem, out_sdk_version.address(), &sdk_version, sizeof(sdk_version)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(SceUID, _vshKernelSearchModuleByName, Ptr<const char> module_name) {
    TRACY_FUNC(_vshKernelSearchModuleByName, module_name);
    return CALL_EXPORT(ksceKernelSearchModuleByName, module_name);
}

EXPORT(int, _vshKernelShutdownSystem) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshLedSetMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmEbootSigConvert) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmEbootSigGenMultiDisc) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmEbootSigGenPs1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmEbootSigGenPsp) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmEbootSigVerify) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmGetLegacyDocKey) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmPspEbootSigGen) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshNpDrmPspEbootVerify) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshPowerSetBatteryFakeStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshRtcGetAlarmTick, Ptr<SceRtcTick> tick, Ptr<int> arg) {
    TRACY_FUNC(_vshRtcGetAlarmTick, tick, arg);
    return CALL_EXPORT(ksceRtcGetAlarmTick, tick, arg);
}

EXPORT(int, _vshRtcGetCurrentSecureTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_vshRtcGetCurrentSecureTick, tick);
    return CALL_EXPORT(ksceRtcGetCurrentSecureTick, tick);
}

EXPORT(int, _vshRtcGetSecureAlarmTick, Ptr<SceRtcTick> tick) {
    TRACY_FUNC(_vshRtcGetSecureAlarmTick, tick);
    return CALL_EXPORT(ksceRtcGetSecureAlarmTick, tick);
}

EXPORT(int, _vshRtcSetAlarmTick, Ptr<const SceRtcTick> tick, int arg) {
    TRACY_FUNC(_vshRtcSetAlarmTick, tick, arg);
    return CALL_EXPORT(ksceRtcSetAlarmTick, tick, arg);
}

EXPORT(int, _vshRtcSetCurrentDebugNetworkTick) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshRtcSetCurrentNetworkTick) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshRtcSetCurrentSecureTick) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshRtcSetCurrentTick) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshRtcSetSecureAlarmTick) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSDfCtlSetBootParameter) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblAimgrGetConsoleId, Ptr<char> console_id) {
    TRACY_FUNC(_vshSblAimgrGetConsoleId, console_id.address());
    if (!console_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    try {
        const uint16_t product_sub_code = emuenv.cfg.pstv_mode ? 0x0201 : 0x0014;
        const auto product_code = console_region_product_code(emuenv.cfg.console_region);
        const auto id = pfsmgr::get_or_create_console_id(emuenv.vita_fs_path / "ux0", product_code, product_sub_code);
        if (!write_guest_memory(thread->cpu->mem, console_id.address(), id.bytes.data(), static_cast<uint32_t>(id.bytes.size())))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        return 0;
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot load emulated Console ID: {}", error.what());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("Cannot load emulated Console ID: out of memory");
        return RET_ERROR(SCE_ERROR_ERRNO_ENOMEM);
    }
}

EXPORT(int, _vshSblAimgrGetPscode) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblAimgrGetPscode2) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblAimgrGetSMI) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblAimgrGetVisibleId) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblAuthMgrVerifySpsfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblGcAuthMgrMlnpsnlAuth1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblGcAuthMgrMlnpsnlAuth2) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info) {
    TRACY_FUNC(_vshSblGetSystemSwVersion, info.address());
    return CALL_EXPORT(vshSblGetSystemSwVersion, info);
}

EXPORT(int, _vshSblSsCreatePassPhrase, Ptr<const uint32_t> parameters, Ptr<void> phrase, Ptr<const void> user_args) {
    TRACY_FUNC(_vshSblSsCreatePassPhrase, parameters, phrase, user_args);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    VshSyscallSizeArgs args{};
    if (!read_vsh_syscall_size_args(mem, user_args, args))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::array<uint32_t, 6> input{};
    if (parameters && (!is_valid_addr_len(mem, parameters.address(), sizeof(input)) || !read_guest_memory(mem, parameters.address(), input.data(), sizeof(input))))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (phrase && args.size > sizeof(AimgrToken))
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);

    AimgrToken output{};
    int32_t result;
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
        result = RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    else if (!parameters || !phrase)
        result = RET_ERROR(0x800f0016u);
    else
        result = aimgrCreatePassPhrase(export_name, input.data(), output.data());

    if (phrase && args.size != 0 && (!is_valid_addr_len(mem, phrase.address(), args.size) || !write_guest_memory(mem, phrase.address(), output.data(), args.size)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return result;
}

EXPORT(int, _vshSblSsDecryptWithPortability, SceUInt32 mode, Ptr<const uint8_t> iv,
    Ptr<const uint8_t> input, Ptr<uint8_t> output) {
    constexpr int invalid_argument = static_cast<int>(0x800f1716u);
    if (emuenv.io.app_path != "vs0:vsh/shell")
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    if (mode != 0 && mode != 3 && mode != 7) {
        LOG_WARN("Unsupported portability key type {}", mode);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    const auto valid_range = [&](Address start, size_t size) {
        if (!start || size - 1 > std::numeric_limits<Address>::max() - start)
            return false;
        for (size_t i = 0; i < size; ++i) {
            if (!Ptr<uint8_t>(start + static_cast<Address>(i)).valid(emuenv.mem))
                return false;
        }
        return true;
    };
    if (!valid_range(iv.address(), 16) || !valid_range(input.address(), 36) || !valid_range(output.address(), 36))
        return RET_ERROR(invalid_argument);

    std::array<uint8_t, 36> src{};
    pfsmgr::AesKey vector{};
    for (size_t i = 0; i < src.size(); ++i)
        src[i] = *Ptr<const uint8_t>(input.address() + static_cast<Address>(i)).get(emuenv.mem);
    for (size_t i = 0; i < vector.size(); ++i)
        vector[i] = *Ptr<const uint8_t>(iv.address() + static_cast<Address>(i)).get(emuenv.mem);
    const uint32_t length = uint32_t(src[0]) | (uint32_t(src[1]) << 8) | (uint32_t(src[2]) << 16) | (uint32_t(src[3]) << 24);
    if (length > 32 || length % 16 != 0)
        return RET_ERROR(invalid_argument);
    try {
        const std::span<const uint8_t> ciphertext(src.data() + 4, length);
        const auto plain = mode == 0 ? std::vector<uint8_t>(ciphertext.begin(), ciphertext.end())
                                     : pfsmgr::getDecryptedPortabilityData(vector, ciphertext, mode, false);
        for (size_t i = 0; i < 4; ++i)
            *Ptr<uint8_t>(output.address() + static_cast<Address>(i)).get(emuenv.mem) = src[i];
        for (size_t i = 0; i < plain.size(); ++i)
            *Ptr<uint8_t>(output.address() + 4 + static_cast<Address>(i)).get(emuenv.mem) = plain[i];
        return 0;
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot decrypt portability data: {}", error.what());
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    }
}

EXPORT(int, _vshSblSsEncryptWithPortability) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblSsGenerateAppKey) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSblSsGetNvsData, SceUInt32 area, Ptr<void> buffer, SceSize size, Ptr<const void> user_args) {
    TRACY_FUNC(_vshSblSsGetNvsData, area, buffer, size, user_args);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    VshSyscallSizeArgs args{};
    MemState &mem = caller->cpu->mem;
    if (!read_vsh_syscall_size_args(mem, user_args, args))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (args.size < size || args.size > 0x20)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    return CALL_EXPORT(sceSblSsGetNvsData, area, buffer, size);
}

EXPORT(int, _vshSblSsSetNvsData, SceUInt32 area, Ptr<const void> buffer, SceSize size, Ptr<const void> user_args) {
    TRACY_FUNC(_vshSblSsSetNvsData, area, buffer, size, user_args);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    VshSyscallSizeArgs args{};
    MemState &mem = caller->cpu->mem;
    if (!read_vsh_syscall_size_args(mem, user_args, args))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (args.size < size || args.size > 0x20)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    return CALL_EXPORT(sceSblSsSetNvsData, area, buffer, size);
}

EXPORT(int, _vshSysconCtrlManualChargeMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetHardwareInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetHardwareInfo2) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetManualChargeMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetManufacturesStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetTemperatureLog) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconGetUsbDetStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshSysconLogReadData) {
    return UNIMPLEMENTED();
}

EXPORT(int, _vshTouchSetTouchEmulationData) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshAppMgrCheckContentInstallPeriod) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshAppMgrCloudDataClearMcId) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshAppMgrDebugSettingNotifyUpdate) {
    return UNIMPLEMENTED();
}

EXPORT(SceUInt32, vshAppMgrGetPfsProcessStatus) {
    TRACY_FUNC(vshAppMgrGetPfsProcessStatus);

    const auto identity = emuenv.kernel.get_process_identity(emuenv.mem);
    const bool primary_uses_pfs = identity && !identity->is_shell() && !identity->is_system_budget()
        && (!identity->self_eboot_param || (identity->self_eboot_param->attribute & 8) == 0);
    const auto game_process = find_game_budget_secondary_app(emuenv);
    const bool secondary_uses_pfs = game_process && game_process->status.process_run_requested
        && (game_process->status.process_attr & 1) == 0;
    const SceUInt32 status = primary_uses_pfs || secondary_uses_pfs ? 1 : 0;

    LOG_INFO("{}: PFS process status={} (primary={}, running secondary game={})",
        export_name, status, primary_uses_pfs, secondary_uses_pfs);
    return status;
}

EXPORT(int, vshCoredumpCafContextCreate) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCoredumpCafContextDestroy) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCoredumpCafFinal) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCoredumpCafHeaderInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCoredumpCafInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCoredumpDeleteCrashReportCaf) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlChangePortAssign) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlGetActiveControllerPort) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlIsBdRemoconConnected) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlRegisterNotifyCallBack) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlSetIdleCancelKey) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlSetIdleCancelThreshold) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlSetTurnOffInterval) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlSetVibrationSetting) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshCtrlUnregisterNotifyCallBack) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, vshDisplayRegisterFrameBufCallback, SceUID uid) {
    return CALL_EXPORT(SceDisplayForDriver_6E22990E, uid);
}

EXPORT(int, vshDisplaySetInvertColors) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshHdmiCecCmdForcedPollingMsg) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshHdmiDisableCec) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshHdmiEnableCec) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageCreateLeaf) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageDeleteLeaf) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageFlush) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageFormat) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageGetFreeLeaves) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageGetLeafSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageIsDirty) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageIsFormatted) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageIsReadOnly) {
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, vshIdStorageLookup, SceSize key, SceSize offset, Ptr<void> buffer, SceSize length) {
    TRACY_FUNC(vshIdStorageLookup, key, offset, buffer.address(), length);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1) {
        LOG_WARN("{} denied IdStorage leaf {} to a non-system process", export_name, key);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    constexpr SceSize leaf_size = 0x200;
    constexpr SceSize shell_startup_settings_leaf = 278;
    constexpr SceSize console_serial_leaf = 274;
    if (key != shell_startup_settings_leaf && key != console_serial_leaf) {
        LOG_WARN("{} does not emulate IdStorage leaf {}", export_name, key);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    if (offset >= leaf_size || length > leaf_size - offset)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (length == 0)
        return 0;

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!buffer || !is_valid_addr_len(caller->cpu->mem, buffer.address(), length))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    std::array<uint8_t, leaf_size> leaf{};
    if (key == console_serial_leaf) {
        try {
            const uint16_t product_sub_code = emuenv.cfg.pstv_mode ? 0x0201 : 0x0014;
            const auto product_code = console_region_product_code(emuenv.cfg.console_region);
            const auto id = pfsmgr::get_or_create_console_id(emuenv.vita_fs_path / "ux0", product_code, product_sub_code);
            constexpr char hex_digits[] = "0123456789ABCDEF";
            for (size_t i = 0; i < id.bytes.size(); ++i) {
                leaf[i * 4] = static_cast<uint8_t>(hex_digits[id.bytes[i] >> 4]);
                leaf[i * 4 + 1] = 0;
                leaf[i * 4 + 2] = static_cast<uint8_t>(hex_digits[id.bytes[i] & 0x0F]);
                leaf[i * 4 + 3] = 0;
            }
        } catch (const std::runtime_error &error) {
            LOG_ERROR("Cannot load the emulated console serial number: {}", error.what());
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        } catch (const std::bad_alloc &) {
            LOG_ERROR("Cannot load the emulated console serial number: out of memory");
            return RET_ERROR(SCE_ERROR_ERRNO_ENOMEM);
        }
    }

    if (!write_guest_memory(caller->cpu->mem, buffer.address(), leaf.data() + offset, length))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

EXPORT(int, vshIdStorageReadLeaf) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageRestart) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageUnformat) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageUpdate) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIdStorageWriteLeaf) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoClearErrorEvent) {
    return UNIMPLEMENTED();
}

EXPORT(SceUID, vshIoCreateErrorEvent, SceInt32 mount_id, SceUInt32 pattern, Ptr<const IoErrorEventInfo> user_info) {
    TRACY_FUNC(vshIoCreateErrorEvent, mount_id, pattern, user_info);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    if (mount_id == 0 || pattern != 1)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    IoErrorEventInfo info{};
    if (!user_info || !is_valid_addr_len(mem, user_info.address(), sizeof(info))
        || !read_guest_memory(mem, user_info.address(), &info, sizeof(info)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (info.reserved0[0] != 0 || info.reserved0[1] != 0 || info.reserved1[0] != 0 || info.reserved1[1] != 0)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    const auto process_id = emuenv.kernel.get_thread_process_id(thread_id);
    if (!process_id)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);

    const std::string event_name = "SceIoErrorEvent" + std::to_string(mount_id);
    if (const SceInt32 error = SimpleEvent::check_create(0, 0, nullptr))
        return RET_ERROR(error);
    const auto event = SimpleEventRef::make(0, event_name.c_str(), 0, thread_id, *process_id);
    const SceUID guid = emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());
    if (guid < 0)
        return guid;
    return CALL_EXPORT(kscePUIDOpenByGUID, 0, guid);
}

EXPORT(SceUID, vshIoCreateMountEvent, SceUInt32 mount_point, SceUInt32 events) {
    TRACY_FUNC(vshIoCreateMountEvent, mount_point, events);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1)
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    const SceUID guid = CALL_EXPORT(SceIofilemgrForDriver_ksceIoCreateMountEvent, mount_point, events);
    if (guid < 0)
        return guid;
    return CALL_EXPORT(kscePUIDOpenByGUID, 0, guid);
}

EXPORT(int, vshIoDeleteErrorEvent) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoDeleteMountEvent) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoFlock) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoGetProcessDefaultPriorityForSystem) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoSetProcessDefaultPriorityForSystem) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshIoUmount) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshKernelCheckModelCapability, int bit) {
    TRACY_FUNC(vshKernelCheckModelCapability, bit);
    if (CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0) != 1) {
        LOG_WARN("{} denied model capability query to a non-system process", export_name);
        return RET_ERROR(SCE_ERROR_ERRNO_ENOSYS);
    }
    return CALL_EXPORT(SceSysrootForDriver_8AA268D6, static_cast<SceUInt32>(bit));
}

EXPORT(int, vshKernelDisableAutoClockDown) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshKernelEnableAutoClockDown) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshKernelSendSysEvent) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshMemoryCardEnableSlowMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshMemoryCardGetCardInsertState) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshMotionNoiseFilterIsAvailable) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshMsifGetMsInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshNpDrmIsLooseAccountBind) {
    STUBBED("Returning false");
    return 0;
}

EXPORT(int, vshNpDrmUpdateAccountId) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshNpDrmUpdateDebugSettings) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshPowerGetWakeupFactor) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshPowerRequestColdReset) {
    TRACY_FUNC(vshPowerRequestColdReset);
    return CALL_EXPORT(scePowerRequestColdReset);
}

EXPORT(int, vshPowerRequestHibernate) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshPowerSetPowerSwMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshPowerSetPsButtonPushTime, int time) {
    TRACY_FUNC(vshPowerSetPsButtonPushTime, time);
    return CALL_EXPORT(kscePowerSetPsButtonPushTime, static_cast<SceUInt32>(time));
}

EXPORT(int, vshPowerSetStandbyButtonPushTime) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshRemovableMemoryGetCardInsertState) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshRtcIsAlarmed) {
    TRACY_FUNC(vshRtcIsAlarmed);
    return CALL_EXPORT(ksceRtcIsAlarmed);
}

EXPORT(int, vshRtcIsSecureAlarmed) {
    TRACY_FUNC(vshRtcIsSecureAlarmed);
    return CALL_EXPORT(ksceRtcIsSecureAlarmed);
}

EXPORT(int, vshRtcRegisterCallback, SceUID callback_id) {
    TRACY_FUNC(vshRtcRegisterCallback, callback_id);
    return CALL_EXPORT(ksceRtcRegisterCallback, callback_id);
}

EXPORT(int, vshRtcRegisterSecureAlarmCallback, SceUID callback_id) {
    TRACY_FUNC(vshRtcRegisterSecureAlarmCallback, callback_id);
    return CALL_EXPORT(ksceRtcRegisterSecureAlarmCallback, callback_id);
}

EXPORT(int, vshRtcSetConf, SceUInt32 date_format, SceUInt32 time_format, SceInt32 timezone, SceUInt32 daylight_saving) {
    TRACY_FUNC(vshRtcSetConf, date_format, time_format, timezone, daylight_saving);
    return CALL_EXPORT(ksceRtcSetConf, date_format, time_format, timezone, daylight_saving);
}

EXPORT(int, vshRtcUnregisterCallback, SceUID callback_id) {
    TRACY_FUNC(vshRtcUnregisterCallback, callback_id);
    return CALL_EXPORT(ksceRtcUnregisterCallback, callback_id);
}

EXPORT(int, vshRtcUnregisterSecureAlarmCallback, SceUID callback_id) {
    TRACY_FUNC(vshRtcUnregisterSecureAlarmCallback, callback_id);
    return CALL_EXPORT(ksceRtcUnregisterSecureAlarmCallback, callback_id);
}

EXPORT(int, vshSblACMgrHasCapability, SceUID pid, int capability) {
    TRACY_FUNC(vshSblACMgrHasCapability, pid, capability);
    return CALL_EXPORT(sceSblACMgrHasCapability, pid, capability) == 1 ? 0 : static_cast<int>(0x800F0902);
}

EXPORT(int, vshSblAimgrIsCEX) {
    STUBBED("Returning true");
    return 1;
}

EXPORT(int, vshSblAimgrIsDEX) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblAimgrIsDolce) {
    return emuenv.cfg.current_config.pstv_mode ? 1 : 0;
}

EXPORT(int, vshSblAimgrIsGenuineDolce) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblAimgrIsGenuineVITA) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblAimgrIsTest) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblAimgrIsTool) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblAimgrIsVITA) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblPmMgrSetSdModeOff) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowControlIduAutoUpdate) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowDtcpIpReset) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowFakeACInstall) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowKeepCoreFile) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowLiblocationChangeModel) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowLoadMagicGate) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowLoadPSPEmuWhiteList) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowMarlinTest) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowNearTest) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowPSPEmuDeleteParameter) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowPSPEmuScreenShot) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowPSPEmuSelectNPEnv) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowPSPEmuShowQAInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowRemotePlayDebug) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowShowTitleUpgradeInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblQafMgrIsAllowSystemAppDebug) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblSsIsDevelopmentMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblUtMgrHasComTestFlag) {
    STUBBED("Returning false; communication test utoken is not emulated");
    return 0;
}

EXPORT(int, vshSblUtMgrHasNpTestFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSblUtMgrHasStoreFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSdGetCardInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconBeginConfigstorageTransaction) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconClearTemperatureLog) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconCommitConfigstorageTransaction) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconEnableHibernateIO) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconEndConfigstorageTransaction) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconGetBatteryCalibData) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconGetLogInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconHasWWAN) {
    return 0;
}

EXPORT(int, vshSysconIduModeClear) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconIduModeSet) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconIsDownLoaderMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconIsIduMode) {
    return emuenv.cfg.demo_mode ? 1 : 0;
}

EXPORT(int, vshSysconIsMCEmuCapable) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconIsShowMode) {
    return emuenv.cfg.show_mode ? 1 : 0;
}

EXPORT(int, vshSysconLoadConfigstorageScript) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconLogStart) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconLogStartWaiting) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconShowModeClear) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconShowModeSet) {
    return UNIMPLEMENTED();
}

EXPORT(int, vshSysconVerifyConfigstorageScript) {
    return UNIMPLEMENTED();
}

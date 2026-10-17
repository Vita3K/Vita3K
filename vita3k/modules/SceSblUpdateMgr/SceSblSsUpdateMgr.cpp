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

#include "SceSblSsUpdateMgr.h"
#include "../SceSblACMgr/SceSblACMgrForDriver.h"

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/update_buffer.h>
#include <kernel/update_mgr.h>
#include <kernel/update_service_sm.h>
#include <mem/functions.h>
#include <modules/system_version.h>
#include <util/syscon_nvs.h>

#include <array>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <unordered_map>
#include <vector>

static int unimplemented_spkg_operation(const char *export_name) {
    LOG_WARN_ONCE("{}: SPKG request processing is not implemented", export_name);
    return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
}

static bool read_spkg_request(MemState &mem, Ptr<SceKernelSpackageArgs> request, SceKernelSpackageArgs &args) {
    return request && read_guest_memory(mem, request.address(), &args, sizeof(args));
}

static bool valid_spkg_range(const MemState &mem, Ptr<void> address, SceSize size) {
    return address && size && is_valid_addr_len(mem, address.address(), size);
}

static int32_t extract_spkg_payload(const char *export_name, MemState &mem, const SceKernelSpackageArgs &args,
    int package_type, std::vector<uint8_t> &extracted) {
    UpdateServiceSpkgMetadata metadata{};
    const bool is_type23 = package_type == SCE_SBL_US_SPKG_TYPE_MANUFACTURING;
    const char *type_name = is_type23 ? "type-23" : "type-27";

    std::vector<uint8_t> package;
    try {
        package.resize(args.size);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("{}: cannot allocate {} bytes to extract {} SPKG", export_name, args.size, type_name);
        return RET_ERROR(SCE_SBL_ERROR_UPD_NO_MEMORY);
    }
    if (!read_guest_memory(mem, args.addr.address(), package.data(), args.size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int32_t extract_result = is_type23
        ? update_service_sm::extract_spkg_package(package, metadata, extracted)
        : update_service_sm::extract_version_launch_spkg_package(package, metadata, extracted);
    if (extract_result < 0) {
        LOG_ERROR("{}: {} SPKG verification/extraction failed: {}", export_name, type_name, log_hex(extract_result));
        return extract_result;
    }
    if (metadata.target_flags != 0) {
        LOG_WARN("{}: {} SPKG requires console target flags 0x{:08X}; console identity is unavailable", export_name,
            type_name, metadata.target_flags);
        return RET_ERROR(SCE_SBL_ERROR_UPD_TARGET_MISMATCH);
    }
    if ((metadata.qa_flags & 1u) != 0) {
        LOG_WARN("{}: {} SPKG requires QA/keyring policy state that is not emulated", export_name, type_name);
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    return 0;
}

static bool supports_spkg_extract_type(int package_type) {
    switch (package_type) {
    case SCE_SBL_US_SPKG_TYPE_UNKNOWN_3:
    case SCE_SBL_US_SPKG_TYPE_UNKNOWN_4:
    case SCE_SBL_US_SPKG_TYPE_VS0:
    case SCE_SBL_US_SPKG_TYPE_OS0_PATCH:
    case SCE_SBL_US_SPKG_TYPE_VS0_PATCH:
    case SCE_SBL_US_SPKG_TYPE_MANUFACTURING:
    case SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH:
    case SCE_SBL_US_SPKG_TYPE_PREINSTALL_DATA_PATCH:
        return true;
    default:
        return false;
    }
}

struct UpdateMgrState {
    std::mutex mutex;
    std::shared_ptr<UpdateBufferPool> buffer_pool = std::make_shared<UpdateBufferPool>();
    std::unordered_map<MemState *, std::shared_ptr<UpdateBufferProcess>> buffer_processes;
    std::unordered_map<MemState *, std::shared_ptr<UpdateSpackageProcess>> spackage_processes;
};

LIBRARY_INIT(SceSblUpdateMgr) {
    emuenv.kernel.obj_store.create<UpdateMgrState>();
}

static std::shared_ptr<UpdateBufferProcess> update_buffer_process(KernelState &kernel, MemState &mem) {
    auto *state = kernel.obj_store.get<UpdateMgrState>();
    const std::lock_guard lock(state->mutex);
    const auto found = state->buffer_processes.find(&mem);
    if (found != state->buffer_processes.end())
        return found->second;

    auto process = std::make_shared<UpdateBufferProcess>();
    process->pool = state->buffer_pool;
    process->mem = &mem;
    state->buffer_processes.emplace(&mem, process);
    return process;
}

static std::shared_ptr<UpdateSpackageProcess> update_spackage_process(KernelState &kernel, MemState &mem) {
    auto *state = kernel.obj_store.get<UpdateMgrState>();
    const std::lock_guard lock(state->mutex);
    const auto found = state->spackage_processes.find(&mem);
    if (found != state->spackage_processes.end())
        return found->second;

    auto process = std::make_shared<UpdateSpackageProcess>();
    state->spackage_processes.emplace(&mem, process);
    return process;
}

namespace sce_sbl_update_mgr {
void release_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<UpdateMgrState>();
    const std::lock_guard lock(state->mutex);
    state->buffer_processes.erase(&mem);
    state->spackage_processes.erase(&mem);
}
} // namespace sce_sbl_update_mgr

EXPORT(int, sceSblUsAllocateBuffer, SceSize size, Ptr<Ptr<void>> buffer) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    MemState &mem = caller->cpu->mem;
    const auto process = update_buffer_process(emuenv.kernel, mem);
    return process->pool->allocate(export_name, mem, size, buffer.address());
}

EXPORT(int, sceSblUsCheckSystemIntegrity) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsExtractSpackage, int package_type, Ptr<SceKernelSpackageArgs> request, Ptr<SceUInt32> result) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    if (!request || !result)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    SceKernelSpackageArgs args{};
    MemState &mem = caller->cpu->mem;
    if (!read_spkg_request(mem, request, args))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!args.addr || !args.size)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    if (!valid_spkg_range(mem, args.addr, args.size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if ((args.flags & 9) != 9)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    if (!supports_spkg_extract_type(package_type))
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    if (package_type != SCE_SBL_US_SPKG_TYPE_MANUFACTURING
        && package_type != SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH)
        return unimplemented_spkg_operation(export_name);
    if (!is_valid_addr_len(mem, result.address(), sizeof(SceUInt32)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto buffer_process = update_buffer_process(emuenv.kernel, mem);
    const SceInt32 acquire_result = buffer_process->pool->acquire(export_name, mem, args.addr.address(), args.size);
    if (acquire_result < 0)
        return acquire_result;
    const auto process = update_spackage_process(emuenv.kernel, mem);

    SceUInt32 handle = 0;
    const SceInt32 begin_result = process->begin(export_name, 3, args.addr, handle);
    if (begin_result < 0) {
        const SceInt32 complete_result = buffer_process->pool->complete(export_name, mem, args.addr.address());
        if (complete_result < 0)
            LOG_ERROR("{}: failed to release SPKG buffer {} after request rejection: {}", export_name, log_hex(args.addr.address()), log_hex(complete_result));
        return begin_result;
    }
    const auto cancel_request = [&] {
        const SceInt32 cancel_result = process->cancel(export_name, 3, handle);
        if (cancel_result < 0)
            LOG_ERROR("{}: failed to cancel SPKG request {}: {}", export_name, handle, log_hex(cancel_result));
    };
    if (package_type == SCE_SBL_US_SPKG_TYPE_MANUFACTURING
        || package_type == SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH) {
        std::vector<uint8_t> extracted;
        const SceInt32 extract_result = extract_spkg_payload(export_name, mem, args, package_type, extracted);
        if (extract_result < 0 || extracted.size() > args.size
            || !write_guest_memory(mem, args.addr.address(), extracted.data(), static_cast<uint32_t>(extracted.size()))) {
            cancel_request();
            const SceInt32 complete_result = buffer_process->pool->complete(export_name, mem, args.addr.address());
            if (complete_result < 0)
                LOG_ERROR("{}: failed to release SPKG buffer {} after extraction failure: {}", export_name,
                    log_hex(args.addr.address()), log_hex(complete_result));
            if (extract_result < 0)
                return extract_result;
            if (extracted.size() > args.size)
                return RET_ERROR(SCE_SBL_ERROR_UPD_BAD_HEADER);
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        }
    }
    if (!write_guest_memory(mem, result.address(), &handle, sizeof(handle))) {
        cancel_request();
        const SceInt32 complete_result = buffer_process->pool->complete(export_name, mem, args.addr.address());
        if (complete_result < 0)
            LOG_ERROR("{}: failed to release SPKG buffer {} after request output failure: {}", export_name, log_hex(args.addr.address()), log_hex(complete_result));
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    const SceInt32 complete_result = buffer_process->pool->complete(export_name, mem, args.addr.address());
    if (complete_result < 0) {
        cancel_request();
        LOG_ERROR("{}: failed to complete SPKG buffer {}: {}", export_name, log_hex(args.addr.address()), log_hex(complete_result));
        return complete_result;
    }
    const SceUInt32 request_result = package_type == SCE_SBL_US_SPKG_TYPE_MANUFACTURING
            || package_type == SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH
        ? SCE_KERNEL_OK
        : SCE_KERNEL_ERROR_NOT_IMPLEMENTED;
    const SceInt32 finish_result = process->finish(export_name, 3, handle, request_result);
    if (finish_result < 0) {
        cancel_request();
        LOG_ERROR("{}: failed to finish SPKG request {}: {}", export_name, handle, log_hex(finish_result));
        return finish_result;
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblUsGetApplicableVersion) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsGetExtractSpackage, int operation, SceUInt32 handle, Ptr<SceKernelSpackageArgs> request) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    if (operation < 1 || operation > 3 || !request)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    SceKernelSpackageArgs args{};
    if (!read_spkg_request(caller->cpu->mem, request, args))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto process = update_spackage_process(emuenv.kernel, caller->cpu->mem);
    UpdateSpackageStatus package_status{};
    const SceInt32 status_result = process->get_status(export_name, operation, handle, package_status);
    if (status_result < 0)
        return status_result;
    if (!handle || !package_status.buffer)
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    args.addr = package_status.buffer;
    if (!write_guest_memory(caller->cpu->mem, request.address(), &args, sizeof(args)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblUsGetSpkgInfo, int package_type, Ptr<SceSblUsSpkgInfo> info) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    if (!info)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    SceSblUsSpkgInfo result{};
    result.size = sizeof(result);
    if (package_type == SCE_SBL_US_SPKG_TYPE_MANUFACTURING) {
        uint32_t version = 0;
        const auto read = syscon_nvs::read_u32(emuenv.vita_fs_path, syscon_nvs::SYSDATA_VERSION_SECTOR,
            syscon_nvs::SYSDATA_VERSION_OFFSET, version);
        if (!read) {
            LOG_ERROR("{}: cannot read virtual SNVS sa0 version: {}", export_name, read.message);
            return RET_ERROR(read.status == syscon_nvs::Status::Missing ? SCE_SBL_US_ERROR_NOT_FOUND : SCE_SBL_US_ERROR_IO);
        }
        result.version = version == syscon_nvs::UNPROGRAMMED ? 0 : version;
        if (!write_guest_memory(caller->cpu->mem, info.address(), &result, sizeof(result)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        LOG_WARN_ONCE("{}: using virtual SNVS; this does not authenticate the sa0 package", export_name);
        return SCE_KERNEL_OK;
    }
    if (package_type != SCE_SBL_US_SPKG_TYPE_SYSTEM) {
        LOG_ERROR("{}: SPKG information for package type {} is not implemented", export_name, package_type);
        return RET_ERROR(SCE_KERNEL_ERROR_NOT_IMPLEMENTED);
    }
    result.version = get_installed_system_version(emuenv.vita_fs_path) | 0x11;
    if (!write_guest_memory(caller->cpu->mem, info.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblUsGetStatus, int operation, SceUInt32 handle, Ptr<SceKernelSpackageArgs> status) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    if (operation < 1 || operation > 3 || !status)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    SceKernelSpackageArgs args{};
    MemState &mem = caller->cpu->mem;
    if (!read_spkg_request(mem, status, args))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!args.seq_no || !args.result || !args.progress || !args.written_rates)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);
    if (!is_valid_addr_len(mem, args.seq_no.address(), sizeof(SceUInt32)) || !is_valid_addr_len(mem, args.result.address(), sizeof(SceUInt32)) || !is_valid_addr_len(mem, args.progress.address(), sizeof(SceUInt32)) || !is_valid_addr_len(mem, args.written_rates.address(), sizeof(SceUInt32)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto process = update_spackage_process(emuenv.kernel, mem);
    UpdateSpackageStatus package_status{};
    const SceInt32 status_result = process->get_status(export_name, operation, handle, package_status);
    if (status_result < 0)
        return status_result;
    const std::array<SceUInt32, 4> values{ package_status.seq_no, package_status.result, package_status.progress, package_status.written_rates };
    const std::array<Ptr<SceUInt32>, 4> outputs{ args.seq_no, args.result, args.progress, args.written_rates };
    for (size_t i = 0; i < values.size(); ++i) {
        if (!write_guest_memory(mem, outputs[i].address(), &values[i], sizeof(values[i])))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblUsGetUpdateMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateOngoing) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInformUpdateStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsInspectSpackage, int package_type, Ptr<SceKernelSpackageArgs> request, Ptr<SceUInt32> result) {
    if (package_type != SCE_SBL_US_SPKG_TYPE_VERSION_LAUNCH)
        return unimplemented_spkg_operation(export_name);

    return export_sceSblUsExtractSpackage(emuenv, thread_id, export_name, package_type, request, result);
}

EXPORT(int, sceSblUsPowerControl) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsReleaseBuffer, Ptr<void> buffer) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!CALL_EXPORT(SceSblACMgrForDriver_IsSystemProgram, 0))
        return RET_ERROR(SCE_SBL_US_ERROR_PERMISSION_DENIED);
    MemState &mem = caller->cpu->mem;
    const auto process = update_buffer_process(emuenv.kernel, mem);
    return process->pool->release(export_name, mem, buffer.address());
}

EXPORT(int, sceSblUsSetSwInfoBin) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetSwInfoInt) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetSwInfoStr) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsSetUpdateMode) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsUpdateSpackage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPup) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupAdditionalSign) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupHeader) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupSegment) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupSegmentById) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceSblUsVerifyPupWatermark) {
    return UNIMPLEMENTED();
}

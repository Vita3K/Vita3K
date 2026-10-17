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

#include "SceProcessmgr.h"

#include <../SceAppMgr/SceAppMgr.h>
#include <../SceKernelThreadMgr/SceThreadmgr.h>
#include <../SceSysmem/SceSysmemForDriver.h>
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/functions.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/vargs.h>
#include <rtc/rtc.h>

#include <array>
#include <limits>
#include <optional>

#include <util/safe_time.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceProcessmgr);

template <>
std::string to_debug_str<SceKernelPowerTickType>(const MemState &mem, SceKernelPowerTickType type) {
    switch (type) {
    case SCE_KERNEL_POWER_TICK_DEFAULT: return "SCE_KERNEL_POWER_TICK_DEFAULT";
    case SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND: return "SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND";
    case SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF: return "SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF";
    case SCE_KERNEL_POWER_TICK_DISABLE_OLED_DIMMING: return "SCE_KERNEL_POWER_TICK_DISABLE_OLED_DIMMING";
    }
    return std::to_string(type);
}

struct VitaTimeval {
    uint32_t tv_sec;
    uint32_t tv_usec;
};
struct VitaTimezone {
    int tz_minuteswest;
    int tz_dsttime;
};

struct SceKernelLibkernelAddresses {
    SceSize size;
    std::array<Address, LIBKERNEL_ADDRESS_COUNT> addresses;
};
static_assert(sizeof(SceKernelLibkernelAddresses) == 0x1C);

EXPORT(void, _sceKernelExitProcessForUser, SceInt32 status) {
    TRACY_FUNC(_sceKernelExitProcessForUser, status);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot exit process for unknown thread {}", thread_id);
        return;
    }
    if (!emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        const auto identity = emuenv.kernel.get_process_identity(caller->cpu->mem);
        if (identity)
            LOG_DEBUG("Secondary process exit requested: api=_sceKernelExitProcessForUser process={} app='{}' thread={} status={} lr={}", identity->pid, identity->app_path, thread_id, log_hex(status), log_hex(caller->cpu->get_lr()));
        if (identity && identity->app_path == "vs0:app/NPXS10083")
            LOG_DEBUG("WebView lifecycle: _sceKernelExitProcessForUser process={} thread={} status={} lr={}", identity->pid, thread_id, log_hex(status), log_hex(caller->cpu->get_lr()));
    }
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        emuenv.kernel.request_process_exit(status);
    } else if (const int error = appmgr_queue_secondary_process_exit(emuenv, thread_id)) {
        LOG_ERROR("Cannot exit secondary process: {}", log_hex(error));
        return;
    }
    caller->exit(status);
}

// Writes 0 as the timer registers address, so libkernel reads the process time with the Core calls.
// A future improvement is a page the guest can't read, whose read faults return the live timer.
EXPORT(SceInt32, _sceKernelGetTimer5Reg, Ptr<Address> registers) {
    TRACY_FUNC(_sceKernelGetTimer5Reg, registers);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const Address none = 0;
    if (!is_valid_addr_len(mem, registers.address(), sizeof(none)) || !copy_to_guest(mem, registers.address(), &none, sizeof(none)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(SceInt32, _sceKernelRegisterLibkernelAddresses, Ptr<const SceKernelLibkernelAddresses> addresses) {
    TRACY_FUNC(_sceKernelRegisterLibkernelAddresses, addresses);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    SceKernelLibkernelAddresses given;
    if (!copy_from_guest(mem, &given, addresses.address(), sizeof(given)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (given.size != sizeof(SceKernelLibkernelAddresses))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    KernelState &kernel = emuenv.kernel;
    const uint64_t now = rtc_get_ticks(kernel.base_tick.tick);
    const auto elapsed = kernel.process_elapsed_time_at(mem, now);
    if (!elapsed)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const uint64_t start = now - *elapsed - kernel.base_tick.tick;
    const std::lock_guard<std::mutex> lock(kernel.mutex);
    auto &registered = kernel.is_primary_address_space(mem) ? kernel.libkernel_addresses : kernel.secondary_libkernel_addresses[&mem];
    for (uint32_t which = 0; which < LIBKERNEL_ADDRESS_COUNT; which++) {
        if (registered[which] || !given.addresses[which])
            continue;
        registered[which] = given.addresses[which];
        if (which != LIBKERNEL_PROCESS_TIME_BASE)
            continue;
        if (!is_valid_addr_len(mem, given.addresses[which], sizeof(start)) || !copy_to_guest(mem, given.addresses[which], &start, sizeof(start))) {
            LOG_ERROR("The process time base {} is not mapped", log_hex(given.addresses[which]));
            break;
        }
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCDialogSessionClose) {
    TRACY_FUNC(sceKernelCDialogSessionClose);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    constexpr Address process_cdialog_heap_offset = 0x88;
    const Ptr<void> process = emuenv.kernel.get_threadmgr_process_object(mem);
    if (!process || process.address() > std::numeric_limits<Address>::max() - process_cdialog_heap_offset
        || !is_valid_addr_len(mem, process.address() + process_cdialog_heap_offset, sizeof(SceUID)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);

    const auto heap = Ptr<SceUID>(process.address() + process_cdialog_heap_offset).get(mem);
    if (!heap)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (*heap == -1)
        return RET_ERROR(SCE_KERNEL_ERROR_UNSUP);

    return CALL_EXPORT(sceKernelShrinkHeap, *heap);
}

EXPORT(int, sceKernelCDialogSetLeaseLimit) {
    TRACY_FUNC(sceKernelCDialogSetLeaseLimit);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem))
        return UNIMPLEMENTED();
    STUBBED("Common-dialog lease limits are not enforced");
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelCallAbortHandler, uint32_t param1, uint32_t param2) {
    TRACY_FUNC(sceKernelCallAbortHandler, param1, param2);
    if (const auto caller = emuenv.kernel.get_thread(thread_id)) {
        auto &cpu = *caller->cpu;
        const auto identity = emuenv.kernel.get_process_identity(cpu.mem);
        if (identity && identity->app_path == "vs0:app/NPXS10083") {
            const Address sp = cpu.get_sp();
            const Address stack_base = caller->stack ? caller->stack->mapped_base() : 0;
            const uint64_t stack_end = uint64_t(stack_base) + caller->stack_size;
            LOG_WARN("WebKit abort: process={} thread='{}' ({}) code={} sp={} lr={}",
                identity->pid, caller->name, thread_id, log_hex(param1), log_hex(sp), log_hex(cpu.get_lr()));
            if (caller->stack && sp >= stack_base && sp < stack_end) {
                // Candidates only: a raw stack scan is not an unwind.
                std::array<Address, 128> words{};
                const auto bytes = static_cast<uint32_t>(std::min<uint64_t>(sizeof(words), stack_end - sp));
                if (copy_from_guest(cpu.mem, words.data(), sp, bytes)) {
                    for (size_t i = 0; i < bytes / sizeof(Address); ++i) {
                        constexpr SceUInt executable = 1; // ELF PF_X
                        const Address code = words[i] & ~Address{ 1 };
                        const auto module = emuenv.kernel.find_module_by_addr(cpu.mem, code);
                        if (!module)
                            continue;
                        for (const auto &segment : module->info.segments) {
                            const Address base = segment.vaddr.address();
                            if ((segment.perms & executable) && code >= base && code - base < segment.memsz) {
                                LOG_WARN("WebKit abort candidate: sp+{} {} {}+{}",
                                    log_hex(i * sizeof(Address)), log_hex(words[i]), module->info.module_name, log_hex(code - base));
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetCurrentProcess) {
    TRACY_FUNC(sceKernelGetCurrentProcess);
    return CALL_EXPORT(sceKernelGetProcessId);
}

static SceUID open_process_terminal(EmuEnvState &emuenv, SceUID thread_id, const char *path, int flags, const char *export_name) {
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("Cannot open process terminal for unknown thread {}", thread_id);
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    if (!emuenv.kernel.is_primary_address_space(thread->cpu->mem))
        return open_secondary_process_terminal(emuenv, thread->cpu->mem, path, flags, export_name);
    return open_file(emuenv.io, path, flags, 0, emuenv.vita_fs_path, export_name);
}

static SceUID get_process_standard_terminal(EmuEnvState &emuenv, SceUID thread_id, size_t index, const char *export_name) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return context.error();
    return context->io->stdio_fds[index];
}

EXPORT(int, sceKernelGetExtraTty) {
    TRACY_FUNC(sceKernelGetExtraTty);
    return open_process_terminal(emuenv, thread_id, "tty3:", SCE_O_WRONLY, export_name);
}

EXPORT(int, sceKernelGetProcessName, char *process_name, uint32_t len) {
    TRACY_FUNC(sceKernelGetProcessName, process_name, len);
    if (!process_name || len > 32 || len == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const SceProcessParam *param = emuenv.kernel.get_process_param(mem).get(mem);
    if (!param || !param->process_name) {
        LOG_ERROR("Cannot get process name: thread {} has no process name", thread_id);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    strncpy(process_name, param->process_name.get(mem), len);
    return 0;
}

EXPORT(Ptr<SceProcessParam>, sceKernelGetProcessParam, void *args) {
    TRACY_FUNC(sceKernelGetProcessParam, args);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot get process parameters for unknown thread {}", thread_id);
        return Ptr<SceProcessParam>{};
    }
    const auto process_param = emuenv.kernel.get_process_param(caller->cpu->mem);
    return process_param;
}

EXPORT(SceInt32, sceKernelGetProcessTimeCore, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetProcessTimeCore, time);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const auto elapsed = emuenv.kernel.process_elapsed_time_at(mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    if (!elapsed)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const SceKernelSysClock now = *elapsed;
    if (!is_valid_addr_len(mem, time.address(), sizeof(now)) || !copy_to_guest(mem, time.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(SceUInt32, sceKernelGetProcessTimeLowCore) {
    TRACY_FUNC(sceKernelGetProcessTimeLowCore);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot get process time for unknown thread {}", thread_id);
        return std::numeric_limits<SceUInt32>::max();
    }
    const auto elapsed = emuenv.kernel.process_elapsed_time_at(caller->cpu->mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    return elapsed ? static_cast<SceUInt32>(*elapsed) : std::numeric_limits<SceUInt32>::max();
}

EXPORT(SceUInt64, sceKernelGetProcessTimeWideCore) {
    TRACY_FUNC(sceKernelGetProcessTimeWideCore);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot get process time for unknown thread {}", thread_id);
        return std::numeric_limits<SceUInt64>::max();
    }
    const auto elapsed = emuenv.kernel.process_elapsed_time_at(caller->cpu->mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    return elapsed ? *elapsed : std::numeric_limits<SceUInt64>::max();
}

EXPORT(int, sceKernelGetProcessTitleId, Ptr<char> title_id, uint32_t len) {
    TRACY_FUNC(sceKernelGetProcessTitleId, title_id, len);
    if (!title_id || len > 32 || len == 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, title_id.address(), len))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const char *caller_title_id = nullptr;
    std::optional<SecondaryAppStatus> secondary_app;
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem)) {
        caller_title_id = emuenv.io.title_id.c_str();
    } else {
        secondary_app = find_secondary_app_by_pid(emuenv, *caller_pid);
        if (!secondary_app) {
            LOG_ERROR("Cannot get title ID for untracked process {}", *caller_pid);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        caller_title_id = secondary_app->status.app_name;
    }

    strncpy(title_id.get(mem), caller_title_id, len);
    return 0;
}

// The process is looked up before the time is copied out, and pid 0 is the caller's process
EXPORT(SceInt32, sceKernelGetRemoteProcessTime, SceUID pid, Ptr<SceKernelSysClock> time) {
    TRACY_FUNC(sceKernelGetRemoteProcessTime, pid, time);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    const auto caller_pid = emuenv.kernel.get_thread_process_id(thread_id);
    if (!caller || !caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (pid != 0 && pid != *caller_pid)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_PID);
    MemState &mem = caller->cpu->mem;
    const auto elapsed = emuenv.kernel.process_elapsed_time_at(mem, rtc_get_ticks(emuenv.kernel.base_tick.tick));
    if (!elapsed)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const SceKernelSysClock now = *elapsed;
    if (!copy_to_guest(mem, time.address(), &now, sizeof(now)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetStderr) {
    TRACY_FUNC(sceKernelGetStderr);
    return get_process_standard_terminal(emuenv, thread_id, 2, export_name);
}

EXPORT(int, sceKernelGetStdin) {
    TRACY_FUNC(sceKernelGetStdin);
    return get_process_standard_terminal(emuenv, thread_id, 0, export_name);
}

EXPORT(int, sceKernelGetStdout) {
    TRACY_FUNC(sceKernelGetStdout);
    return get_process_standard_terminal(emuenv, thread_id, 1, export_name);
}

EXPORT(int, sceKernelIsCDialogAvailable) {
    TRACY_FUNC(sceKernelIsCDialogAvailable);
    return 1;
}

EXPORT(int, sceKernelIsGameBudget) {
    TRACY_FUNC(sceKernelIsGameBudget);
    return UNIMPLEMENTED();
}

EXPORT(VitaTime, sceKernelLibcClock) {
    TRACY_FUNC(sceKernelLibcClock);
    return static_cast<VitaTime>(emuenv.kernel.process_time());
}

EXPORT(int, sceKernelLibcGettimeofday, VitaTimeval *timeAddr, VitaTimezone *tzAddr) {
    TRACY_FUNC(sceKernelLibcGettimeofday, timeAddr, tzAddr);
    const auto ticks = rtc_get_ticks(emuenv.kernel.base_tick.tick) - RTC_OFFSET;
    if (timeAddr != nullptr) {
        timeAddr->tv_sec = static_cast<std::uint32_t>(ticks / VITA_CLOCKS_PER_SEC);
        timeAddr->tv_usec = ticks % VITA_CLOCKS_PER_SEC;
    }
    if (tzAddr != nullptr) {
        std::time_t t = std::time(nullptr);

        tm localtime_tm = {};

        SAFE_LOCALTIME(&t, &localtime_tm);
        std::time_t lt = mktime(&localtime_tm);
        tzAddr->tz_minuteswest = static_cast<int>((lt - t) / 60);
    }
    return 0;
}

static int libc_time_to_date(EmuEnvState &emuenv, SceUID thread_id, Ptr<const VitaTime> time,
    Ptr<VitaTM> date, bool local, const char *export_name) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    auto &mem = caller->cpu->mem;
    VitaTime guest_time;
    if (time) {
        if (!read_guest_memory(mem, time.address(), &guest_time, sizeof(guest_time)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    } else {
        guest_time = static_cast<VitaTime>((rtc_get_ticks(emuenv.kernel.base_tick.tick) - RTC_OFFSET) / VITA_CLOCKS_PER_SEC);
    }
    int32_t timezone = 0;
    uint32_t daylight_saving = 0;
    bool configured = false;
    {
        const std::lock_guard lock(emuenv.rtc_config_mutex);
        configured = emuenv.rtc_config_initialized;
        timezone = emuenv.rtc_timezone_minutes;
        daylight_saving = emuenv.rtc_daylight_saving_minutes;
    }
    time_t host_time = static_cast<time_t>(static_cast<int64_t>(guest_time)
        + (local && configured ? (static_cast<int64_t>(timezone) + daylight_saving) * 60 : 0));
    const bool shifted_before_epoch = host_time < 0 && configured;
    if (shifted_before_epoch)
        host_time += static_cast<time_t>(146097LL * 24 * 60 * 60);
    tm host_date{};
#ifdef _WIN32
    const bool converted = (local && !configured ? SAFE_LOCALTIME(&host_time, &host_date) : SAFE_GMTIME(&host_time, &host_date)) == 0;
#else
    const bool converted = (local && !configured ? SAFE_LOCALTIME(&host_time, &host_date) : SAFE_GMTIME(&host_time, &host_date)) != nullptr;
#endif
    if (!converted) {
        LOG_ERROR("{}: failed to convert time {}", export_name, guest_time);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    if (shifted_before_epoch)
        host_date.tm_year -= 400;
    const VitaTM result{ host_date.tm_sec, host_date.tm_min, host_date.tm_hour, host_date.tm_mday,
        host_date.tm_mon, host_date.tm_year + 1900, host_date.tm_wday, host_date.tm_yday,
        configured ? static_cast<int>(daylight_saving != 0) : host_date.tm_isdst };
    if (date && !write_guest_memory(mem, date.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return 0;
}

EXPORT(int, sceKernelLibcGmtime_r, Ptr<const VitaTime> time, Ptr<VitaTM> date) {
    TRACY_FUNC(sceKernelLibcGmtime_r, time, date);
    return libc_time_to_date(emuenv, thread_id, time, date, false, export_name);
}

EXPORT(int, sceKernelLibcLocaltime_r, Ptr<const VitaTime> time, Ptr<VitaTM> date) {
    TRACY_FUNC(sceKernelLibcLocaltime_r, time, date);
    return libc_time_to_date(emuenv, thread_id, time, date, true, export_name);
}

EXPORT(int, sceKernelLibcMktime, VitaTM *date, VitaTime *time, uint64_t *param_3) {
    TRACY_FUNC(sceKernelLibcMktime, date, time);
    // param_3 - result, 8 bytes, unused
    if (!date) {
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }
    bool year_1900 = false;
    if (date->tm_year >= 1900) {
        date->tm_year -= 1900;
        year_1900 = true;
    }
    tm host_tm = {};
    // Copy the input date to host_tm and use that on mktime instead of the input directly
    // to avoid stack corruption on systems where tm size is different
    memcpy(&host_tm, date, sizeof(VitaTM));
    auto time_local = mktime(&host_tm);
    memcpy(date, &host_tm, sizeof(VitaTM));
    if (year_1900) {
        date->tm_year += 1900;
    }
    if (time)
        *time = static_cast<VitaTime>(time_local);
    if (param_3)
        *param_3 = time_local;
    return 0;
}

EXPORT(VitaTime, sceKernelLibcTime, VitaTime *time) {
    TRACY_FUNC(sceKernelLibcTime, time);
    const auto secs = (rtc_get_ticks(emuenv.kernel.base_tick.tick) - RTC_OFFSET) / VITA_CLOCKS_PER_SEC;

    if (time) {
        *time = static_cast<VitaTime>(secs);
    }

    return static_cast<VitaTime>(secs);
}

EXPORT(int, sceKernelPowerLock) {
    TRACY_FUNC(sceKernelPowerLock);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelPowerTick, SceKernelPowerTickType type) {
    TRACY_FUNC(sceKernelPowerTick, type);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelPowerUnlock) {
    TRACY_FUNC(sceKernelPowerUnlock);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceKernelRegisterProcessTerminationCallback, SceUID pid, SceUID callback_id) {
    TRACY_FUNC(sceKernelRegisterProcessTerminationCallback, pid, callback_id);
    const SceInt32 result = emuenv.kernel.register_process_termination_callback(pid, callback_id);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(SceInt32, sceKernelUnregisterProcessTerminationCallback, SceUID pid, SceUID callback_id) {
    TRACY_FUNC(sceKernelUnregisterProcessTerminationCallback, pid, callback_id);
    const SceInt32 result = emuenv.kernel.unregister_process_termination_callback(pid, callback_id);
    return result < 0 ? RET_ERROR(result) : result;
}

EXPORT(int, sceKernelGetMainModuleSdkVersion) {
    TRACY_FUNC(sceKernelGetMainModuleSdkVersion);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const Ptr<SceProcessParam> process_param_ptr = emuenv.kernel.get_process_param(mem);
    SceProcessParam copied_param{};
    SceProcessParam *process_param = process_param_ptr.get(mem);
    if (!emuenv.kernel.is_primary_address_space(mem) && process_param_ptr) {
        const GuestMemoryRange range{ process_param_ptr.address(), sizeof(copied_param) };
        if (!module::read_pinned_guest_memory(mem, range, [&] {
                auto *bytes = reinterpret_cast<uint8_t *>(&copied_param);
                for (size_t i = 0; i < sizeof(copied_param); ++i)
                    bytes[i] = *Ptr<const uint8_t>(range.address + static_cast<Address>(i)).get(mem);
            })) {
            LOG_ERROR("sceKernelGetMainModuleSdkVersion: invalid process parameter for thread {}", thread_id);
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        }
        process_param = &copied_param;
    }
    if (process_param && (process_param->magic == '2PSP') && (process_param->version != 0)) {
        return process_param->fw_version;
    } else {
        return 0;
    }
}

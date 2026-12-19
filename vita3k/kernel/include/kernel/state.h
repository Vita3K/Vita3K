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

#pragma once

#include <cpu/common.h>
#include <kernel/callback.h>
#include <kernel/debugger.h>
#include <kernel/memory.h>
#include <kernel/object_store.h>
#include <kernel/sync_primitives.h>
#include <kernel/types.h>
#include <mem/allocator.h>
#include <mem/ptr.h>
#include <mem/util.h>
#include <rtc/rtc.h>
#include <util/containers.h>
#include <util/self_auth_info.h>
#include <util/types.h>

#include <emuenv/app_launch_request.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

struct ThreadState;
struct MemState;

struct CodecEngineBlock;

// The addresses libkernel registers when it starts, in the order of its block
enum LibkernelAddress : uint32_t {
    LIBKERNEL_EXIT_THREAD, // Where a thread's entry returns to, it calls sceKernelExitThread
    LIBKERNEL_EXIT_DELETE_THREAD, // The same with sceKernelExitDeleteThread
    LIBKERNEL_CALLBACK_RETURN, // Where a callback returns to
    LIBKERNEL_COREDUMP_HANDLER_RUNNER, // The coredump handler thread's entry, it calls the handler with its argument
    LIBKERNEL_PROCESS_TIME_BASE, // Where the kernel writes the process start time
    LIBKERNEL_PMUSERENR, // Where the kernel writes the PMUSERENR value
    LIBKERNEL_ADDRESS_COUNT,
};

// Where a module is in its load, start, stop and unload
enum class ModuleState : uint8_t {
    none,
    loaded,
    starting,
    resident,
    stopping,
    stopped,
};

// An export library of a module, in the process list while the module is started
struct ExportLibrary {
    // The export entry in the module's memory
    Address entry;
    // The next library in the process list
    ExportLibrary *next;
    // The library of the same NID and name this one hides from the list
    ExportLibrary *older;
    bool registered;
};

struct KernelModule {
    SceKernelModuleInfo info;
    // The memory block of each segment, null for a segment the module doesn't have
    std::array<MemBlockRef, MODULE_INFO_NUM_SEGMENTS> segment_blocks;
    ModuleState state;
    Ptr<const uint8_t> info_segment_address;
    uint32_t info_offset;
    // SCE_KERNEL_MODULE_FLAG_* bits
    uint16_t flags;
    // The program authority ID from the SELF's app info, 0 for a plain ELF
    uint64_t auth_id;
    // The SceKernelModuleThreadParam blocks its start and stop threads take, 0 for none
    Address start_thread_param;
    Address stop_thread_param;
    std::vector<ExportLibrary> libraries;

    // Sets the state and the state the module info calls report
    void set_state(ModuleState new_state);
};
using SceKernelModulePtr = std::shared_ptr<KernelModule>;

using ThreadStateRef = Ref<ThreadState>;
using CodecEngineBlocks = std::map<SceUID, CodecEngineBlock>;
using SlotToAddress = std::map<SceUID, Ptr<Ptr<void>>>;
using ThreadStateRefs = std::map<SceUID, ThreadStateRef>;
using SceKernelModuleInfoPtrs = std::map<SceUID, SceKernelModulePtr>;
using ExportNids = unordered_map_fast<uint32_t, Address>;
// A NID hashes the function name alone, so same-named exports from different libraries collide.
using LibExportNids = unordered_map_fast<uint64_t, Address>;
// The plain NID entry outlives taiHEN and HLE redirects, so its owner is tracked apart from its address.
using ExportNidOwners = unordered_map_fast<uint32_t, uint32_t>;
constexpr uint64_t lib_export_key(uint32_t library_nid, uint32_t nid) {
    return (static_cast<uint64_t>(library_nid) << 32) | nid;
}

using NotFoundVars = std::map<Address, uint32_t>;
using CallImportFunc = std::function<CallResult(CPUState &cpu, uint32_t nid, SceUID thread_id)>;

struct CodecEngineBlock {
    uint32_t size;
    int32_t vaddr;
};

// A module of the sysmodule table: how many loaded ids use it and its UID, -1 for one it skipped
struct SysmoduleRecord {
    uint32_t count = 0;
    SceUID uid = 0;
};

// A sysmodule id: how many loads it has and how many of its modules are loaded so far
struct SysmoduleSlot {
    uint16_t count = 0;
    uint16_t progress = 0;
};

// What sysmodule keeps for the process, a load or unload holds the mutex all along
struct Sysmodules {
    std::mutex mutex;
    std::array<SysmoduleRecord, SYSMODULE_MODULE_COUNT> records;
    std::array<SysmoduleSlot, SYSMODULE_COUNT> ids;
    std::array<SysmoduleSlot, SYSMODULE_INTERNAL_COUNT> internal_ids;
};

struct CorenumAllocator {
    BitmapAllocator alloc;
    std::mutex lock;

    void set_max_core_count(const std::size_t max);

    int new_corenum();
    void free_corenum(const int num);
};

struct VarBindingInfo {
    void *entries;
    uint32_t size;
    const KernelModule *module;
};

// An imported function's stub and the fields of its import entry
struct FuncBindingInfo {
    Address entry_address;
    uint32_t library_nid;
    Address library_name;
    uint16_t version;
    // SCE_KERNEL_IMPORT_ATTR_* bits
    uint16_t attr;
    // The library the stub is linked to, null when it calls the HLE function or an export no library owns
    const ExportLibrary *library;
};

using VarBindingInfos = std::multimap<uint32_t, VarBindingInfo>;
using FuncBindingInfos = std::multimap<uint32_t, FuncBindingInfo>;

using ModuleUidByNid = std::map<uint32_t, uint32_t>;

// The NID of each guest import stub, indexed by address.
class ImportStubs {
    mutable std::shared_mutex mutex;
    std::unordered_map<Address, uint32_t> nids;

public:
    void add(Address address, uint32_t nid) {
        const std::lock_guard lock(mutex);
        nids.insert_or_assign(address, nid);
    }

    void remove(Address address) {
        const std::lock_guard lock(mutex);
        nids.erase(address);
    }

    void clear() {
        const std::lock_guard lock(mutex);
        nids.clear();
    }

    std::optional<uint32_t> find(Address address) const {
        const std::shared_lock lock(mutex);
        const auto it = nids.find(address);
        if (it != nids.end())
            return it->second;
        return std::nullopt;
    }
};

struct KernelState {
    KernelState();

    std::mutex mutex;
    CodecEngineBlocks codec_blocks;

    Ptr<const void> tls_address = Ptr<const void>(0);
    unsigned int tls_psize = 0;
    unsigned int tls_msize = 0;

    // Thread manager objects other than threads, by UID
    KernelObjects objects;
    // The objects the kernel made for itself, which no guest UID reaches
    KernelObjects kernel_objects;

    ImportStubs import_stubs;
    ThreadStateRefs threads;
    void *jni_env;
    void *jni_activity;

    SceKernelModuleInfoPtrs loaded_modules;
    // The app's program authority ID, the one of its main module
    uint64_t auth_id = 0;
    std::optional<SceSelfAuthInfo> self_auth_info;
    Sysmodules sysmodules;

    // the variables in this block must be accessed by first locking export_nids_mutex
    std::mutex export_nids_mutex;
    ExportNids export_nids;
    LibExportNids export_nids_by_lib;
    ExportNidOwners export_nid_owners;
    // The stub word of each imported variable that no library exports
    ExportNids var_stubs;
    // The export libraries an import can link to, the newest first
    ExportLibrary *libraries = nullptr;
    FuncBindingInfos func_binding_infos;
    VarBindingInfos var_binding_infos;
    ModuleUidByNid module_uid_by_nid;

    bool cpu_opt;
    CorenumAllocator corenum_allocator;
    CallImportFunc call_import;

    // Thumb NOP and WFI that guest functions called by the kernel return to
    Address halt_instruction = 0;

    ObjectStore obj_store;

    // The system time when the process started
    uint64_t process_start = 0;
    SceRtcTick base_tick;
    // Returns the time since the process started
    uint64_t process_time() const;
    // Returns the process time at a system time
    uint64_t process_time_at(uint64_t time) const;
    Ptr<SceProcessParam> process_param;
    // Keeps the pages with no memory away from the app's code block. Only PCSG00307 has it.
    bool no_code_extras = false;
    // The addresses libkernel registers, each one keeps the first address it gets
    std::array<Address, LIBKERNEL_ADDRESS_COUNT> libkernel_addresses{};
    Ptr<void> client_vtable = Ptr<void>(0);
    Ptr<Address> shellsvc_client = Ptr<Address>(0);
    Ptr<void> libc_dso_handle_main = Ptr<void>(0);
    // The stack canary every thread gets in TLS slot 7. The console makes one for each process from
    // its MT19937. One fixed word keeps runs repeatable.
    static constexpr SceUInt32 STACK_CHECK_GUARD = 0xC325C2A7;

    Debugger debugger;

    // kubridge exception handlers (DABT=0, PABT=1, UNDEF=2)
    static constexpr int EXCEPTION_HANDLER_MAX = 3;
    std::atomic<Address> exception_handlers[EXCEPTION_HANDLER_MAX]{};
    std::condition_variable thread_deleted_cond;

    // The next UID of any kind, memory blocks too, in the Vita's form: positive, odd and with bit 30
    // set
    SceUID get_next_uid() {
        return static_cast<SceUID>(0x40000000 | next_uid++ << 1 | 1);
    }

    // The random number generator of the random number calls, seeded once, and its lock
    std::mutex random_mutex;
    std::mt19937_64 random_generator{ std::random_device{}() };
    // Fills out with random numbers
    void random_numbers(std::span<uint64_t> out);

    bool init(MemState &mem, const CallImportFunc &call_import, bool cpu_opt);
    void deinit(MemState &mem);
    void load_process_param(MemState &mem, Ptr<uint32_t> ptr);
    // Creates a dormant thread and its memory with these creation arguments, attr without
    // SCE_KERNEL_THREAD_ATTR_USER, or gives the error that stopped it
    std::expected<ThreadStateRef, SceInt32> create_thread(MemState &mem, std::string_view name, ThreadEntry entry, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr);

    ThreadStateRef get_thread(SceUID thread_id);

    Ptr<Ptr<void>> get_thread_tls_addr(MemState &mem, SceUID thread_id, int key);

    // Whether the emulator pause holds every thread. Threads read it without mutex, under their own lock.
    bool is_threads_paused() const { return threads_paused; }
    // Pauses every thread, and the threads created until the pause ends, or lets them run again
    void set_threads_paused(bool paused);
    // Stops every thread for the debugger, and the threads created until it lets them go, or lets
    // them run again
    void set_threads_suspended(bool suspended);

    // Adds handler to the objects and the list under a new UID and returns the UID
    SceUID register_thread_event_handler(ThreadEventHandlerRef handler);
    // Deletes handler, false if it is no longer listed. A handler still running is unlisted when
    // its last run ends.
    bool unregister_thread_event_handler(ThreadEventHandler &handler);

    // The registered thread event handlers in registration order, borrowed. A handler stays listed
    // while it runs, and each run holds a reference to it.
    std::mutex thread_event_handlers_mutex;
    IntrusiveList<ThreadEventHandler, MemberLink<&ThreadEventHandler::kernel_link>> thread_event_handlers;

    // Kill all guest threads and block until they have exited. Must only be called from a host thread.
    void process_exit();
    std::function<void(int, std::optional<AppLaunchRequest>)> process_exit_callback;
    // Ends the app from any thread without waiting, with no thread mutex or object lock held
    void request_process_exit(int res, std::optional<AppLaunchRequest> relaunch = std::nullopt);

    void set_memory_watch(bool enabled);
    void invalidate_jit_cache(Address start, size_t length);
    // A copy of the info of the module that holds the address, made under the kernel lock
    std::optional<SceKernelModuleInfo> find_module_by_addr(Address address);
    // Tells if the size bytes at address overlap a module segment the guest can't write
    bool is_read_only_module_range(Address address, uint32_t size);

private:
    // Deletes every thread, with mutex not held: a delete of a waiting thread may wait for the lock
    // of the object it waits on, whose holder may need mutex to go on
    void remove_threads();

    std::atomic<uint32_t> next_uid{ 1 };
    std::atomic<bool> threads_paused{ false };
    bool threads_suspended = false;
    // The process is exiting, so a thread still being created ends as well
    bool process_exiting = false;

public:
    // Declared last so the service stops before the tables are destroyed.
    TimerService timers;
};

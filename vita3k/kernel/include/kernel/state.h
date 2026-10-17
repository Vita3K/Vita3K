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
#include <kernel/codec_engine_block.h>
#include <kernel/debugger.h>
#include <kernel/memory.h>
#include <kernel/object_store.h>
#include <kernel/process_local_storage.h>
#include <kernel/relocation.h>
#include <kernel/scheduler.h>
#include <kernel/sync_primitives.h>
#include <kernel/types.h>
#include <mem/allocator.h>
#include <mem/ptr.h>
#include <mem/util.h>
#include <rtc/rtc.h>
#include <util/containers.h>
#include <util/self_auth_info.h>
#include <util/self_eboot_param.h>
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
#include <span>
#include <string>
#include <utility>
#include <vector>

struct ThreadState;
struct MemState;
struct SecondaryMemblockState;

struct ModuleImportSnapshot {
    uint32_t library_nid = 0;
    std::vector<uint32_t> function_nids;
    std::vector<Ptr<uint32_t>> function_entries;
    std::vector<std::vector<uint32_t>> function_relocations;
    std::vector<uint32_t> variable_nids;
    std::vector<Ptr<uint32_t>> variable_entries;
    std::vector<std::vector<uint32_t>> variable_relocations;
};

class SharedMemory;

struct ModuleExportSnapshot {
    uint32_t library_nid = 0;
    size_t function_count = 0;
    std::vector<uint32_t> nids;
    std::vector<Ptr<uint32_t>> entries;
};

struct ModuleLinkageSnapshot {
    std::vector<ModuleImportSnapshot> imports;
    std::vector<ModuleExportSnapshot> exports;
};

struct SharedModuleSegmentMapping {
    uint8_t *backing = nullptr;
    Address address = 0;
    uint32_t size = 0;
};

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
    KernelModule() = default;
    explicit KernelModule(MemState &mem)
        : address_space(&mem) {}

    SceKernelModuleInfo info{};
    std::shared_ptr<SysmemState> sysmem;
    // The memory block of each segment, null for a segment the module doesn't have
    std::array<MemBlockRef, MODULE_INFO_NUM_SEGMENTS> segment_blocks;
    std::array<Block, MODULE_INFO_NUM_SEGMENTS> shared_address_reservations;
    ModuleState state = ModuleState::none;
    Ptr<const uint8_t> info_segment_address;
    uint32_t info_offset = 0;
    uint32_t module_nid = 0;
    uint16_t module_flags = 0;
    // SCE_KERNEL_MODULE_FLAG_* bits
    uint16_t flags = 0;
    // The program authority ID from the SELF's app info, 0 for a plain ELF
    uint64_t auth_id = 0;
    // The SceKernelModuleThreadParam blocks its start and stop threads take, 0 for none
    Address start_thread_param = 0;
    Address stop_thread_param = 0;
    std::vector<ExportLibrary> libraries;

    // Sets the state and the state the module info calls report
    void set_state(ModuleState new_state);
    MemState *address_space = nullptr;
    std::optional<ModuleLinkageSnapshot> linkage_snapshot;
    std::array<std::vector<uint8_t>, MODULE_INFO_NUM_SEGMENTS> shared_initial_segments;
    std::array<std::shared_ptr<SharedMemory>, MODULE_INFO_NUM_SEGMENTS> shared_segment_backings;
    // Per-process linker writes keep their pages private; unchanged pages still share the backing.
    std::array<bool, MODULE_INFO_NUM_SEGMENTS> shared_segments_copy_on_write{};
    bool shared_module_original = false;
    std::shared_ptr<KernelModule> shared_mapping_source;
    std::vector<SharedModuleSegmentMapping> shared_mappings;
    // Protected by module_linker_mutex; prevents unloading shared backing pages.
    uint32_t shared_mapping_references = 0;
    // Acquired under module_linker_mutex so unload cannot free segments during startup.
    std::atomic_uint startup_references{ 0 };
    // Protected by the secondary dynamic module loader's mutex.
    std::optional<SceInt32> secondary_start_result;
    bool secondary_start_pending = false;
};
using SceKernelModulePtr = std::shared_ptr<KernelModule>;

class ModuleStartLease {
public:
    ModuleStartLease(const ModuleStartLease &) = delete;
    ModuleStartLease &operator=(const ModuleStartLease &) = delete;
    ModuleStartLease(ModuleStartLease &&other) noexcept
        : module_(std::move(other.module_)) {}
    ~ModuleStartLease() {
        if (module_)
            --module_->startup_references;
    }
    const SceKernelModulePtr &module() const { return module_; }

private:
    friend struct KernelState;
    explicit ModuleStartLease(SceKernelModulePtr module)
        : module_(std::move(module)) { ++module_->startup_references; }
    SceKernelModulePtr module_;
};

struct ProcessStartModules {
    ModuleStartLease main;
    std::vector<SceKernelModulePtr> preloaded;
};

enum class ProcessStartResult {
    Success,
    MainModuleUnavailable,
    MainThreadCreationFailed,
    PreloadModuleStartFailed,
    MainThreadStartFailed,
};

using ThreadStatePtr = ThreadStateRef;
using ThreadStatePtrs = std::map<SceUID, ThreadStatePtr>;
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
using LoadedSysmodules = std::map<SceSysmoduleModuleId, std::vector<SceUID>>;
using LoadedInternalSysmodules = std::vector<SceSysmoduleInternalModuleId>;

struct CorenumAllocator {
    BitmapAllocator alloc;
    std::mutex lock;

    void set_max_core_count(const std::size_t max);

    int new_corenum();
    void free_corenum(const int num);
};

struct VarBindingInfo {
    Ptr<uint32_t> entry;
    uint32_t size = 0;
    const KernelModule *module = nullptr;
    uint32_t module_nid = 0;
    SegmentInfosForReloc segments;
    std::vector<uint32_t> relocation_entries;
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

struct ThreadTlsInfo {
    Ptr<const void> address = Ptr<const void>(0);
    unsigned int initialized_size = 0;
    unsigned int total_size = 0;
};

struct ProcessIdentity {
    std::string app_path;
    std::string self_name;
    SceUID pid = 0;
    ProcessBudgetType budget_type = ProcessBudgetType::game;
    SceUID budget_id = SCE_KERNEL_GAME_BUDGET_UID;
    bool budget_type_explicit = false;
    std::optional<SceSelfAuthInfo> self_auth_info;
    std::optional<SceSelfEbootParam> self_eboot_param;
    std::optional<std::array<uint8_t, 16>> self_license_key;
    SceUInt32 enlarge_game_memory_size = 0;

    bool is_game_budget() const { return budget_id == SCE_KERNEL_GAME_BUDGET_UID; }
    bool is_system_budget() const { return budget_id == SCE_KERNEL_SHELL_BUDGET_UID; }
    bool is_mini_budget() const { return budget_type == ProcessBudgetType::mini; }
    const char *budget_name() const {
        switch (budget_type) {
        case ProcessBudgetType::mini: return "mini";
        case ProcessBudgetType::game: return "game";
        case ProcessBudgetType::system: return "system";
        case ProcessBudgetType::kernel: return "kernel";
        }
        return "unknown";
    }
    bool is_shell() const { return app_path == "vs0:vsh/shell"; }
    bool is_firmware_app() const { return is_shell() || app_path.starts_with("vs0:app/") || app_path.starts_with("vs0:vsh/"); }
};

struct ThreadEventRegistration {
    Ptr<const void> handler = Ptr<const void>(0);
    Address common = 0;
    SceUID target = 0;
    SceUID process_id = 0;
};

struct ProcessThreadEventRegistrations {
    ThreadEventRegistration start;
    ThreadEventRegistration end;
};

struct LibcExitHandler {
    Ptr<void> function;
    Ptr<void> object;
    Ptr<void> dso;
};

struct GuestCallbackRegistration {
    MemState *address_space = nullptr;
    Address callback = 0;
    Address argument = 0;
};

using VarBindingInfos = std::multimap<uint32_t, VarBindingInfo>;
using FuncBindingInfos = std::multimap<uint32_t, FuncBindingInfo>;
using VariableStubs = std::map<uint32_t, Address>;

struct VariableExportLayer {
    Address module_segment;
    Address address;
};

struct VariableExportStack {
    std::optional<Address> fallback;
    std::vector<VariableExportLayer> layers;
};
using VariableExportStacks = std::map<uint32_t, VariableExportStack>;

using ModuleUidByNid = std::map<uint32_t, uint32_t>;
using ModuleUidLayers = std::map<uint32_t, std::vector<uint32_t>>;

struct ModuleBindingTables {
    ExportNids exports;
    LibExportNids library_exports;
    ExportNidOwners export_owners;
    FuncBindingInfos function_imports;
    VarBindingInfos variable_imports;
    VariableStubs variable_stubs;
    VariableExportStacks variable_exports;
};

struct ProcessIpmiObjects {
    Block client_vtable;
    Block shellsvc_client;
};

struct ModuleBindingView {
    ExportNids &exports;
    LibExportNids &library_exports;
    ExportNidOwners &export_owners;
    FuncBindingInfos &function_imports;
    VarBindingInfos &variable_imports;
    VariableStubs &variable_stubs;
    VariableExportStacks &variable_exports;
};

struct KernelState {
    KernelState();

    std::mutex mutex;
    std::mutex threadmgr_process_mutex;
    CodecEngineBlocks codec_blocks;

    Ptr<const void> tls_address = Ptr<const void>(0);
    unsigned int tls_psize = 0;
    unsigned int tls_msize = 0;
    std::mutex thread_event_mutex;
    std::map<SceUID, ProcessThreadEventRegistrations> thread_event_registrations;

    // Thread manager objects other than threads, by UID
    KernelObjects objects;
    // The objects the kernel made for itself, which no guest UID reaches
    KernelObjects kernel_objects;

    ThreadStateRefs threads;
    void *jni_env;
    void *jni_activity;

    SceKernelModuleInfoPtrs loaded_modules;
    // The app's program authority ID, the one of its main module
    uint64_t auth_id = 0;
    Sysmodules sysmodules;
    // Both maps are protected by mutex and keyed by the owning address space.
    std::map<const MemState *, LoadedSysmodules> loaded_sysmodules;
    std::map<const MemState *, LoadedInternalSysmodules> loaded_internal_sysmodules;

    std::mutex module_linker_mutex;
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
    VariableStubs variable_stubs;
    VariableExportStacks variable_exports;
    std::map<uint32_t, std::vector<Address>> hle_variable_allocations;
    std::map<const MemState *, ModuleUidByNid> module_uid_by_nid;
    std::map<const MemState *, ModuleUidLayers> module_uid_layers;
    std::map<const MemState *, ModuleBindingTables> secondary_module_bindings;

    // The caller holds export_nids_mutex while using the returned references.
    ModuleBindingView module_bindings(const MemState &mem);

    bool cpu_opt;
    bool cpu_fastmem;
    CorenumAllocator corenum_allocator;
    Scheduler sched;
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
    std::map<const MemState *, std::array<Address, LIBKERNEL_ADDRESS_COUNT>> secondary_libkernel_addresses;
    Ptr<void> client_vtable = Ptr<void>(0);
    Ptr<Address> shellsvc_client = Ptr<Address>(0);
    Ptr<void> libc_dso_handle_main = Ptr<void>(0);
    // The stack canary every thread gets in TLS slot 7. The console makes one for each process from
    // its MT19937. One fixed word keeps runs repeatable.
    static constexpr SceUInt32 STACK_CHECK_GUARD = 0xC325C2A7;

    // Protected by mutex; guest allocations must be released before their MemState.
    std::map<MemState *, ProcessIpmiObjects> ipmi_objects_by_memory;
    ProcessLocalStorage process_local_storage;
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

    bool init(MemState &mem, const CallImportFunc &call_import, bool cpu_opt, bool cpu_fastmem, bool thread_scheduler);
    void deinit(MemState &mem);
    // The caller holds export_nids_mutex when loading a module's process parameters.
    void load_process_param(MemState &mem, Ptr<uint32_t> ptr);
    // The caller holds export_nids_mutex when removing a module's process parameters.
    void unload_process_param(MemState &mem, Ptr<uint32_t> ptr);
    Ptr<SceProcessParam> get_process_param(MemState &mem);
    bool register_process_identity(MemState &mem, ProcessIdentity identity);
    bool set_process_identity_auth_info(MemState &mem, SceSelfAuthInfo auth_info);
    bool set_process_identity_eboot_param(MemState &mem, SceSelfEbootParam eboot_param);
    bool set_process_identity_budget(MemState &mem, ProcessBudgetType budget_type, std::optional<SceUID> budget_id = std::nullopt);
    std::optional<ProcessIdentity> get_process_identity(MemState &mem);
    bool set_threadmgr_process_object(MemState &mem, Ptr<void> process);
    Ptr<void> get_threadmgr_process_object(MemState &mem);
    bool set_threadmgr_process_class(MemState &mem, Ptr<void> process_class);
    Ptr<void> get_threadmgr_thread_class(MemState &mem);
    Ptr<void> get_threadmgr_exception_class(MemState &mem);
    bool register_threadmgr_process_resource(MemState &mem, SceUID uid);
    SceInt32 register_process_termination_callback(SceUID pid, SceUID callback_id);
    SceInt32 unregister_process_termination_callback(SceUID pid, SceUID callback_id);
    bool notify_process_termination_callbacks(MemState &mem);
    std::optional<SceSelfAuthInfo> get_process_self_auth_info(SceUID pid);
    // Valid only during a call from a registered guest thread; teardown waits for those calls.
    ObjectStore *get_process_object_store(MemState &mem);
    std::shared_ptr<SecondaryMemblockState> secondary_memblocks(MemState &mem, std::shared_ptr<SecondaryMemblockState> candidate);
    std::shared_ptr<SecondaryMemblockState> existing_secondary_memblocks(MemState &mem);
    std::optional<uint64_t> process_elapsed_time_at(MemState &mem, uint64_t clock_tick);
    bool set_libc_dso_handle_main(MemState &mem, Ptr<void> handle);
    std::optional<Ptr<void>> get_libc_dso_handle_main(MemState &mem);
    bool register_libc_exit_handler(MemState &mem, LibcExitHandler handler);
    std::optional<LibcExitHandler> take_libc_exit_handler(MemState &mem, Ptr<void> dso);
    void set_thread_tls_info(MemState &mem, ThreadTlsInfo info);
    ThreadTlsInfo get_thread_tls_info(MemState &mem);
    // Call before destroying an address space, after its threads have stopped.
    void clear_thread_tls_info(MemState &mem);
    // Blocks until this address space's guest threads and in-flight creations have ended. Host only.
    void stop_threads_in_address_space(MemState &mem);
    // Release thread resources after stop_threads_in_address_space; the caller must prevent new
    // uses of the address space, unload its modules, and release outstanding ThreadState references
    // before destroying it.
    bool release_thread_address_space(MemState &mem);
    // Creates a dormant thread with these creation arguments, attr without
    // SCE_KERNEL_THREAD_ATTR_USER, or gives the error that stopped it
    std::expected<ThreadStateRef, SceInt32> create_thread(MemState &mem, std::string_view name, ThreadEntry entry, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr);

    ThreadStateRef get_thread(SceUID thread_id);
    ThreadStatePtr create_process_main_thread(MemState &mem, const char *name, Ptr<const void> entry_point);
    SceInt32 start_process_main_thread(const ThreadStatePtr &thread, std::span<const std::string> args);
    ProcessStartResult start_process(MemState &mem, const char *name, SceUID main_module_id, std::span<const std::string> args,
        const std::function<void(const ThreadStatePtr &)> &on_main_created,
        const std::function<bool(KernelModule &)> &start_module,
        const std::function<void(const ThreadStatePtr &)> &on_preloaded_modules_started);
    SceInt32 run_module_entry(const KernelModule &module, bool start, SceSize args, Ptr<const void> argp);
    ThreadStatePtr create_thread_from_caller(const ThreadStatePtr &caller, const char *name, Ptr<const void> entry_point, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr);
    SceKernelModulePtr find_module(const MemState &mem, SceUID module_id);
    std::optional<ProcessStartModules> get_process_start_modules(const MemState &mem, SceUID main_module_id);
    std::optional<ModuleStartLease> acquire_module_start(const MemState &mem, const SceKernelModulePtr &module);

    std::optional<SceUID> get_thread_process_id(SceUID thread_id);
    bool is_primary_address_space(const MemState &mem) const { return primary_address_space == &mem; }
    Block reserve_shared_module_address(SceSize size, Address fixed_base = 0);
    SceInt32 check_primary_address_space_access(SceUID thread_id, const char *operation);
    SceInt32 check_primary_process_target(SceUID thread_id, SceUID target_pid, const char *operation);
    // The session module loader currently only supports the primary address space.
    SceInt32 check_primary_module_loader(SceUID thread_id);

    Ptr<Ptr<void>> get_thread_tls_addr(SceUID thread_id, int key);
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
    // The session callback is only valid for the primary address space until targeted exit exists.
    SceInt32 request_process_exit(SceUID caller_id, int res, std::optional<AppLaunchRequest> relaunch = std::nullopt);
    void set_process_debug_suspend_hook(MemState &mem, Address hook, Address argument);
    void set_process_delete_callback(MemState &mem, Address callback);

    void set_memory_watch(bool enabled);
    void invalidate_jit_cache(Address start, size_t length);
    void invalidate_jit_cache(MemState &mem, Address start, size_t length);
    // A copy of the info of the module that holds the address, made under the kernel lock
    std::optional<SceKernelModuleInfo> find_module_by_addr(Address address);
    // Tells if the size bytes at address overlap a module segment the guest can't write
    bool is_read_only_module_range(const MemState &mem, Address address, uint32_t size);
    SceKernelModulePtr find_module_by_addr(const MemState &mem, Address address);

private:
    // Deletes every thread, with mutex not held: a delete of a waiting thread may wait for the lock
    // of the object it waits on, whose holder may need mutex to go on
    void remove_threads();

    std::mutex guest_callback_mutex;
    std::map<uint32_t, GuestCallbackRegistration> driver_callbacks;
    GuestCallbackRegistration process_debug_suspend_hook;
    GuestCallbackRegistration process_delete_callback;

    SceKernelModulePtr find_module_by_path(const MemState &mem, const std::string &path);

private:
    struct ThreadAddressSpaceState {
        size_t creating = 0;
        bool stopping = false;
        bool releasing = false;
        bool termination_callbacks_dispatching = false;
        bool termination_callbacks_notified = false;
        std::optional<ProcessIdentity> identity;
        Ptr<void> threadmgr_process_object{};
        Ptr<void> threadmgr_process_class{};
        Block threadmgr_thread_class;
        Block threadmgr_thread_class_name;
        Block threadmgr_exception_class;
        Block threadmgr_exception_class_name;
        std::vector<SceUID> threadmgr_process_resources;
        uint64_t start_tick = 0;
        Ptr<void> libc_dso_handle_main{};
        std::vector<LibcExitHandler> libc_exit_handlers;
        bool libc_exit_warning_logged = false;
        std::shared_ptr<SecondaryMemblockState> memblocks;
        std::unique_ptr<ObjectStore> object_store;
        std::vector<CallbackPtr> process_termination_callbacks;
    };
    Address get_thread_return_code(MemState &mem);
    std::mutex process_param_mutex;
    std::map<MemState *, Ptr<SceProcessParam>> process_params;
    struct ProcessLibcExport {
        Address published;
        std::optional<Address> previous;
    };
    std::map<MemState *, ProcessLibcExport> process_libc_exports;
    MemState *primary_address_space = nullptr;
    std::map<MemState *, ThreadTlsInfo> thread_tls_by_memory;
    std::map<MemState *, Block> thread_return_code_by_memory;
    std::map<MemState *, ThreadAddressSpaceState> thread_address_spaces;
    std::condition_variable termination_callbacks_cond;
    SceUID next_process_id = 1;
    std::atomic<uint32_t> next_uid{ 1 };
    std::atomic<bool> threads_paused{ false };
    bool threads_suspended = false;
    // The process is exiting, so a thread still being created ends as well
    bool process_exiting = false;

public:
    // Declared last so the service stops before the tables are destroyed.
    TimerService timers;
};

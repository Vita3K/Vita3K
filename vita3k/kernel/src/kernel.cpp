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

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#endif

#include <cpu/arm.h>
#include <cpu/common.h>
#include <kernel/load_self.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/sysmem_state.h>
#include <mem/functions.h>

#include <kernel/thread/thread_state.h>

#include <cpu/state.h>
#include <mem/ptr.h>
#include <util/log.h>
#include <util/thread.h>
#include <util/time.h>

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <thread>
#include <utility>

SceInt32 copy_uid_name(const MemState &mem, Ptr<const char> name, SceUInt32 attr, UidName &out) {
    if (!name)
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    // Only the first 32 bytes are read, so a name that fills them may end at a page the app can't read
    const int length = strncpy_from_guest(mem, out.data(), name.address(), out.size());
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (length < static_cast<int>(out.size()))
        return SCE_KERNEL_OK;
    out.back() = '\0';
    return (attr & SCE_KERNEL_ATTR_OPENABLE) ? SCE_KERNEL_ERROR_UID_NAME_TOO_LONG : SCE_KERNEL_OK;
}

namespace {

struct GuestSceClass {
    Address next;
    Address root;
    Address prev;
    Address name;
    Address uidclass;
    SceUInt32 attributes;
    SceUInt16 itemsize;
    SceUInt16 itemsize_aligned;
    SceUInt32 default_object_type;
    Address create_callback;
    Address destroy_callback;
    SceUInt32 magic;
};

static_assert(sizeof(GuestSceClass) == 0x2C);

constexpr Address process_image_param_offset = 0x1C0;

void sync_process_image_param(MemState &mem, Ptr<void> process, Ptr<SceProcessParam> param) {
    if (!process)
        return;

    auto *process_param = Ptr<Address>(process.address() + process_image_param_offset).get(mem);
    if (!process_param) {
        LOG_ERROR("ThreadMgr process object {} has no accessible process image parameter field", log_hex(process.address()));
        return;
    }
    *process_param = param.address();
}

Ptr<void> create_threadmgr_guest_class(MemState &mem, Block &class_block, Block &name_block, const char *name, SceUInt16 item_size) {
    // These guest descriptors satisfy the import ABI; GUID class dispatch remains separate.
    if (class_block && name_block)
        return class_block.get_ptr<void>();

    Block new_name = alloc_block(mem, std::strlen(name) + 1, "ThreadMgr class name");
    Block new_class = alloc_block(mem, sizeof(GuestSceClass), "ThreadMgr class");
    auto *name_data = new_name.get_ptr<char>().get(mem);
    auto *class_data = new_class.get_ptr<GuestSceClass>().get(mem);
    if (!name_data || !class_data)
        return {};

    std::memcpy(name_data, name, std::strlen(name) + 1);
    const Address class_address = new_class.get();
    *class_data = GuestSceClass{
        .next = class_address,
        .root = class_address,
        .prev = class_address,
        .name = new_name.get(),
        .uidclass = 0,
        .attributes = 0,
        .itemsize = item_size,
        .itemsize_aligned = item_size,
        .default_object_type = 0,
        .create_callback = 0,
        .destroy_callback = 0,
        .magic = 0xABCE9DA5,
    };
    class_block = std::move(new_class);
    name_block = std::move(new_name);
    return class_block.get_ptr<void>();
}

} // namespace

int CorenumAllocator::new_corenum() {
    const std::lock_guard<std::mutex> guard(lock);

    uint32_t size = 1;
    return alloc.allocate_from(0, size);
}

std::shared_ptr<SecondaryMemblockState> KernelState::secondary_memblocks(MemState &mem, std::shared_ptr<SecondaryMemblockState> candidate) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (&mem == primary_address_space || it == thread_address_spaces.end() || !it->second.identity || it->second.stopping)
        return {};
    if (!it->second.memblocks) {
        if (candidate && it->second.identity && it->second.identity->budget_type == ProcessBudgetType::game)
            candidate->user_memory_limit = GAME_PART_SIZE + MiB(it->second.identity->enlarge_game_memory_size);
        it->second.memblocks = std::move(candidate);
    }
    return it->second.memblocks;
}

std::shared_ptr<SecondaryMemblockState> KernelState::existing_secondary_memblocks(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    return it != thread_address_spaces.end() ? it->second.memblocks : nullptr;
}

void CorenumAllocator::free_corenum(const int num) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.free(num, 1);
}

void CorenumAllocator::set_max_core_count(const std::size_t max) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.set_maximum(max);
}

// TODO implement cross platform debug thread name setter and eliminate SDL thread
struct ThreadParams {
    KernelState *kernel = nullptr;
    // Passed in rather than looked up, since the guest may delete the thread before it starts
    ThreadStateRef thread;
    SDL_Semaphore *host_may_destroy_params = nullptr;
    int allocated_core = -1;
};

static int SDLCALL thread_function(void *data) {
    assert(data != nullptr);
    ThreadParams params = *static_cast<const ThreadParams *>(data);
    SDL_SignalSemaphore(params.host_may_destroy_params);
    ThreadStateRef thread = std::move(params.thread);
    util::set_current_thread_name(thread->name);
#ifdef TRACY_ENABLE
    if (thread->name[0] != '\0') {
        tracy::SetThreadName(thread->name);
    } else {
        std::string th_name = "TID:" + std::to_string(thread->id);
        tracy::SetThreadName(th_name.c_str());
    }
#endif

    thread->run_loop();
    const uint32_t r0 = thread->cpu->get_reg(0);
    const SceUID id = thread->id;
    // release our reference first so the erase below destroys the ThreadState before process_exit() is woken
    thread = nullptr;

    {
        std::lock_guard<std::mutex> lock(params.kernel->mutex);
        params.kernel->threads.erase(id);
        if (params.allocated_core >= 0)
            params.kernel->corenum_allocator.free_corenum(params.allocated_core);
        params.kernel->thread_deleted_cond.notify_all();
    }
    return static_cast<int>(r0);
}

KernelState::KernelState()
    : debugger(*this) {
}

ModuleBindingView KernelState::module_bindings(const MemState &mem) {
    if (&mem == primary_address_space)
        return { export_nids, export_nids_by_lib, export_nid_owners, func_binding_infos, var_binding_infos, variable_stubs, variable_exports };

    auto &tables = secondary_module_bindings[&mem];
    return { tables.exports, tables.library_exports, tables.export_owners, tables.function_imports, tables.variable_imports, tables.variable_stubs, tables.variable_exports };
}

Block KernelState::reserve_shared_module_address(SceSize size, Address fixed_base) {
    if (!primary_address_space || !size)
        return {};
    if (fixed_base && (fixed_base < USER_SHARED_BASE || fixed_base - USER_SHARED_BASE >= MiB(256) || size > MiB(256) - (fixed_base - USER_SHARED_BASE)))
        return {};
    const SceSize alignment = std::max(GUEST_PAGE_SIZE, std::min(std::bit_floor(size), MEMBLOCK_SIZE_MAX_ALIGNMENT));
    MemState *const primary = primary_address_space;
    const Address address = fixed_base ? allocate_at(*primary, fixed_base, size, "shared module reservation")
                                       : allocate(*primary, USER_SHARED_BASE, MiB(256), size, alignment, "shared module reservation");
    return address ? Block(address, [primary](Address base) { deallocate(*primary, base); }) : Block{};
}

bool KernelState::init(MemState &mem, const CallImportFunc &call_import, bool cpu_opt, bool thread_scheduler) {
    libkernel_addresses = {};
    secondary_libkernel_addresses.clear();
    timers.start();
    primary_address_space = &mem;
    corenum_allocator.set_max_core_count(MAX_CORE_COUNT);
    sched.set_enabled(thread_scheduler);
    process_start = util::steady_time_us();
    base_tick = { rtc_base_ticks() };
    thread_address_spaces[&mem].start_tick = rtc_get_ticks(base_tick.tick);
    this->call_import = call_import;
    this->cpu_opt = cpu_opt;

    if (get_thread_return_code(mem))
        return true;
    timers.stop();
    return false;
}

void KernelState::load_process_param(MemState &mem, Ptr<uint32_t> ptr) {
    const SceProcessParam *param = ptr.cast<SceProcessParam>().get(mem);
    if (param->version == 0) {
        // Homebrews built with old vitasdk
        return;
    }
    if (&mem == primary_address_space) {
        process_param = ptr.cast<SceProcessParam>();
        objects.any_uid_kind = param->fw_version < 0x03100000;
    }
    {
        const std::lock_guard<std::mutex> lock(process_param_mutex);
        process_params.insert_or_assign(&mem, ptr.cast<SceProcessParam>());
        const auto bindings = module_bindings(mem);
        const auto previous = bindings.exports.find(0xDF084DFA);
        auto [state, inserted] = process_libc_exports.try_emplace(&mem);
        if (inserted)
            state->second.previous = previous == bindings.exports.end()
                ? std::nullopt
                : std::optional<Address>(previous->second);
        state->second.published = param->sce_libc_param.address();
    }
    module_bindings(mem).exports[0xDF084DFA] = param->sce_libc_param.address();
    sync_process_image_param(mem, get_threadmgr_process_object(mem), ptr.cast<SceProcessParam>());
}

void KernelState::unload_process_param(MemState &mem, Ptr<uint32_t> ptr) {
    {
        const std::lock_guard<std::mutex> lock(process_param_mutex);
        const auto process = process_params.find(&mem);
        if (process == process_params.end() || process->second.address() != ptr.address())
            return;
        const auto state = process_libc_exports.find(&mem);
        auto bindings = module_bindings(mem);
        const auto current = bindings.exports.find(0xDF084DFA);
        if (state != process_libc_exports.end() && current != bindings.exports.end() && current->second == state->second.published) {
            if (state->second.previous)
                current->second = *state->second.previous;
            else
                bindings.exports.erase(current);
        }
        process_params.erase(process);
        process_libc_exports.erase(&mem);
        if (&mem == primary_address_space) {
            process_param = nullptr;
            objects.any_uid_kind = false;
        }
    }
    sync_process_image_param(mem, get_threadmgr_process_object(mem), get_process_param(mem));
}

Ptr<SceProcessParam> KernelState::get_process_param(MemState &mem) {
    const std::lock_guard<std::mutex> lock(process_param_mutex);
    const auto it = process_params.find(&mem);
    return it == process_params.end() ? Ptr<SceProcessParam>{} : it->second;
}

bool KernelState::register_process_identity(MemState &mem, ProcessIdentity identity) {
    if (identity.app_path.empty()) {
        LOG_ERROR("Cannot register a process with an empty application path");
        return false;
    }
    const std::lock_guard<std::mutex> lock(mutex);
    const auto existing_state = thread_address_spaces.find(&mem);
    if (process_exiting || (existing_state != thread_address_spaces.end() && (existing_state->second.stopping || existing_state->second.identity || existing_state->second.creating != 0))) {
        LOG_ERROR("Cannot register process identity '{}' in an occupied or stopping address space", identity.app_path);
        return false;
    }
    for (const auto &[_, thread] : threads) {
        if (&thread->cpu->mem == &mem) {
            LOG_ERROR("Cannot register process identity '{}' after threads have been created", identity.app_path);
            return false;
        }
    }
    if (identity.pid != 0 || next_process_id <= 0 || next_process_id == std::numeric_limits<SceUID>::max()) {
        LOG_ERROR("Cannot allocate process ID for '{}'", identity.app_path);
        return false;
    }
    if (!identity.budget_type_explicit) {
        identity.budget_type = ProcessBudgetType::game;
        identity.budget_id = SCE_KERNEL_GAME_BUDGET_UID;
    } else {
        switch (identity.budget_type) {
        case ProcessBudgetType::game:
            if (identity.budget_id != 0 && identity.budget_id != SCE_KERNEL_GAME_BUDGET_ALIAS && identity.budget_id != SCE_KERNEL_GAME_BUDGET_UID) {
                LOG_ERROR("Cannot register process '{}' with budget ID {} for GAME type", identity.app_path, log_hex(identity.budget_id));
                return false;
            }
            identity.budget_id = SCE_KERNEL_GAME_BUDGET_UID;
            break;
        case ProcessBudgetType::system:
            if (identity.budget_id != 0 && identity.budget_id != SCE_KERNEL_SHELL_BUDGET_ALIAS && identity.budget_id != SCE_KERNEL_SHELL_BUDGET_UID) {
                LOG_ERROR("Cannot register process '{}' with budget ID {} for SYSTEM type", identity.app_path, log_hex(identity.budget_id));
                return false;
            }
            identity.budget_id = SCE_KERNEL_SHELL_BUDGET_UID;
            break;
        case ProcessBudgetType::mini:
            if (identity.budget_id == 0)
                identity.budget_id = get_next_uid();
            if (identity.budget_id <= 0 || identity.budget_id == SCE_KERNEL_GAME_BUDGET_ALIAS || identity.budget_id == SCE_KERNEL_SHELL_BUDGET_ALIAS
                || identity.budget_id == SCE_KERNEL_GAME_BUDGET_UID || identity.budget_id == SCE_KERNEL_SHELL_BUDGET_UID) {
                LOG_ERROR("Cannot register MINI process '{}' with reserved budget ID {}", identity.app_path, log_hex(identity.budget_id));
                return false;
            }
            break;
        case ProcessBudgetType::kernel:
            LOG_ERROR("Cannot register user process '{}' with KERNEL budget type", identity.app_path);
            return false;
        }
    }
    identity.pid = next_process_id++;
    auto &state = thread_address_spaces[&mem];
    LOG_INFO("Registered process {} for '{}' (budget type {}, budget ID {})", identity.pid,
        identity.app_path, identity.budget_name(), log_hex(identity.budget_id));
    if (&mem != primary_address_space || !state.start_tick)
        state.start_tick = rtc_get_ticks(base_tick.tick);
    state.identity = std::move(identity);
    return true;
}

bool KernelState::set_process_identity_auth_info(MemState &mem, SceSelfAuthInfo auth_info) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto process = thread_address_spaces.find(&mem);
    if (process == thread_address_spaces.end() || !process->second.identity) {
        LOG_ERROR("Cannot set SELF authentication info for an unregistered process");
        return false;
    }
    process->second.identity->self_auth_info = std::move(auth_info);
    return true;
}

bool KernelState::set_process_identity_eboot_param(MemState &mem, SceSelfEbootParam eboot_param) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto process = thread_address_spaces.find(&mem);
    if (process == thread_address_spaces.end() || !process->second.identity) {
        LOG_ERROR("Cannot set SELF eboot parameters for an unregistered process");
        return false;
    }
    if (!process->second.identity->budget_type_explicit) {
        const ProcessBudgetType budget_type = eboot_param.app_mem_size_kb == 0
            ? ProcessBudgetType::game
            : ProcessBudgetType::mini;
        if (budget_type != process->second.identity->budget_type) {
            process->second.identity->budget_type = budget_type;
            process->second.identity->budget_id = budget_type == ProcessBudgetType::game
                ? SCE_KERNEL_GAME_BUDGET_UID
                : get_next_uid();
        }
    }
    process->second.identity->self_eboot_param = std::move(eboot_param);
    return true;
}

bool KernelState::set_process_identity_budget(MemState &mem, ProcessBudgetType budget_type, std::optional<SceUID> budget_id) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto process = thread_address_spaces.find(&mem);
    if (process == thread_address_spaces.end() || !process->second.identity) {
        LOG_ERROR("Cannot set budget for an unregistered process");
        return false;
    }
    SceUID resolved_budget_id = budget_id.value_or(0);
    switch (budget_type) {
    case ProcessBudgetType::game:
        if (resolved_budget_id != 0 && resolved_budget_id != SCE_KERNEL_GAME_BUDGET_ALIAS && resolved_budget_id != SCE_KERNEL_GAME_BUDGET_UID) {
            LOG_ERROR("Cannot assign budget ID {} to GAME process", log_hex(resolved_budget_id));
            return false;
        }
        resolved_budget_id = SCE_KERNEL_GAME_BUDGET_UID;
        break;
    case ProcessBudgetType::system:
        if (resolved_budget_id != 0 && resolved_budget_id != SCE_KERNEL_SHELL_BUDGET_ALIAS && resolved_budget_id != SCE_KERNEL_SHELL_BUDGET_UID) {
            LOG_ERROR("Cannot assign budget ID {} to SYSTEM process", log_hex(resolved_budget_id));
            return false;
        }
        resolved_budget_id = SCE_KERNEL_SHELL_BUDGET_UID;
        break;
    case ProcessBudgetType::mini:
        if (resolved_budget_id == 0) {
            resolved_budget_id = process->second.identity->budget_type == ProcessBudgetType::mini
                ? process->second.identity->budget_id
                : get_next_uid();
        }
        if (resolved_budget_id <= 0 || resolved_budget_id == SCE_KERNEL_GAME_BUDGET_ALIAS || resolved_budget_id == SCE_KERNEL_SHELL_BUDGET_ALIAS
            || resolved_budget_id == SCE_KERNEL_GAME_BUDGET_UID || resolved_budget_id == SCE_KERNEL_SHELL_BUDGET_UID) {
            LOG_ERROR("Cannot assign reserved budget ID {} to MINI process", log_hex(resolved_budget_id));
            return false;
        }
        break;
    case ProcessBudgetType::kernel:
        LOG_ERROR("Cannot assign KERNEL budget type to a user process");
        return false;
    }
    process->second.identity->budget_type = budget_type;
    process->second.identity->budget_id = resolved_budget_id;
    process->second.identity->budget_type_explicit = true;
    return true;
}

std::optional<ProcessIdentity> KernelState::get_process_identity(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    return it == thread_address_spaces.end() ? std::nullopt : it->second.identity;
}

bool KernelState::set_threadmgr_process_object(MemState &mem, Ptr<void> process) {
    if (!process || !process.get(mem)) {
        LOG_ERROR("ThreadMgr received an invalid process object at {}", log_hex(process.address()));
        return false;
    }

    std::vector<ThreadStatePtr> existing_threads;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = thread_address_spaces.find(&mem);
        if (it == thread_address_spaces.end() || it->second.stopping) {
            LOG_ERROR("ThreadMgr process object has no active address space");
            return false;
        }
        it->second.threadmgr_process_object = process;
        for (const auto &[_, thread] : threads) {
            if (&thread->cpu->mem == &mem)
                existing_threads.push_back(thread);
        }
    }

    for (const ThreadStatePtr &thread : existing_threads) {
        if (!thread->set_threadmgr_process_object(process)) {
            LOG_ERROR("Failed to attach thread {} to ThreadMgr process object {}", thread->id, log_hex(process.address()));
            for (const ThreadStatePtr &attached : existing_threads)
                attached->unlink_threadmgr_process_object();
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = thread_address_spaces.find(&mem);
            if (it != thread_address_spaces.end() && it->second.threadmgr_process_object.address() == process.address())
                it->second.threadmgr_process_object.reset();
            return false;
        }
    }
    sync_process_image_param(mem, process, get_process_param(mem));
    return true;
}

Ptr<void> KernelState::get_threadmgr_process_object(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    return it == thread_address_spaces.end() ? Ptr<void>{} : it->second.threadmgr_process_object;
}

bool KernelState::set_threadmgr_process_class(MemState &mem, Ptr<void> process_class) {
    if (!process_class || !process_class.get(mem)) {
        LOG_ERROR("ThreadMgr received an invalid process class at {}", log_hex(process_class.address()));
        return false;
    }

    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || it->second.stopping)
        return false;
    it->second.threadmgr_process_class = process_class;
    return true;
}

Ptr<void> KernelState::get_threadmgr_thread_class(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || it->second.stopping)
        return {};
    return create_threadmgr_guest_class(mem, it->second.threadmgr_thread_class, it->second.threadmgr_thread_class_name,
        "SceUIDThreadClass", 0x200);
}

Ptr<void> KernelState::get_threadmgr_exception_class(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || it->second.stopping)
        return {};
    return create_threadmgr_guest_class(mem, it->second.threadmgr_exception_class, it->second.threadmgr_exception_class_name,
        "SceUIDExceptionClass", 0x38);
}

bool KernelState::register_threadmgr_process_resource(MemState &mem, SceUID uid) {
    if (uid <= 0)
        return false;
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || it->second.stopping)
        return false;
    it->second.threadmgr_process_resources.push_back(uid);
    return true;
}

SceInt32 KernelState::register_process_termination_callback(SceUID pid, SceUID callback_id) {
    if (pid == 0 || callback_id == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto process = std::find_if(
            thread_address_spaces.begin(), thread_address_spaces.end(), [pid](const auto &entry) {
                return entry.second.identity && entry.second.identity->pid == pid;
            });
        if (process == thread_address_spaces.end() || process->second.stopping)
            return SCE_KERNEL_ERROR_INVALID_PID;
    }

    const Ref<KernelObject> object = objects.find(callback_id);
    if (!object)
        return SCE_KERNEL_ERROR_INVALID_UID;
    if (object->get_uid_class() != UidClass::callback)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    const CallbackPtr callback = ref_cast<Callback>(object);
    if (!callback)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    const std::lock_guard<std::mutex> lock(mutex);
    const auto process = std::find_if(
        thread_address_spaces.begin(), thread_address_spaces.end(), [pid](const auto &entry) {
            return entry.second.identity && entry.second.identity->pid == pid;
        });
    if (process == thread_address_spaces.end() || process->second.stopping)
        return SCE_KERNEL_ERROR_INVALID_PID;
    process->second.process_termination_callbacks.push_back(callback);
    return SCE_KERNEL_OK;
}

SceInt32 KernelState::unregister_process_termination_callback(SceUID pid, SceUID callback_id) {
    if (pid == 0 || callback_id == 0)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto process = std::find_if(
            thread_address_spaces.begin(), thread_address_spaces.end(), [pid](const auto &entry) {
                return entry.second.identity && entry.second.identity->pid == pid;
            });
        if (process == thread_address_spaces.end())
            return SCE_KERNEL_ERROR_INVALID_PID;
    }

    const Ref<KernelObject> object = objects.find(callback_id);
    if (!object)
        return SCE_KERNEL_ERROR_INVALID_UID;
    if (object->get_uid_class() != UidClass::callback)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;

    const std::lock_guard<std::mutex> lock(mutex);
    const auto process = std::find_if(
        thread_address_spaces.begin(), thread_address_spaces.end(), [pid](const auto &entry) {
            return entry.second.identity && entry.second.identity->pid == pid;
        });
    if (process == thread_address_spaces.end())
        return SCE_KERNEL_ERROR_INVALID_PID;
    auto &callbacks = process->second.process_termination_callbacks;
    const auto callback = std::find_if(callbacks.begin(), callbacks.end(), [callback_id](const CallbackPtr &entry) {
        return entry->uid == callback_id;
    });
    if (callback == callbacks.end())
        return SCE_KERNEL_ERROR_PROCESS_CALLBACK_NOTFOUND;
    callbacks.erase(callback);
    return SCE_KERNEL_OK;
}

bool KernelState::notify_process_termination_callbacks(MemState &mem) {
    SceUID pid = 0;
    std::vector<CallbackRef> callbacks;
    {
        std::unique_lock<std::mutex> lock(mutex);
        auto state = thread_address_spaces.find(&mem);
        if (state == thread_address_spaces.end()) {
            LOG_ERROR("Cannot notify termination callbacks for an unregistered address space");
            return false;
        }
        termination_callbacks_cond.wait(lock, [&] {
            state = thread_address_spaces.find(&mem);
            return state == thread_address_spaces.end() || !state->second.termination_callbacks_dispatching;
        });
        state = thread_address_spaces.find(&mem);
        if (state == thread_address_spaces.end())
            return false;
        if (state->second.termination_callbacks_notified)
            return true;
        state->second.termination_callbacks_dispatching = true;
        pid = state->second.identity ? state->second.identity->pid : 0;
        callbacks = state->second.process_termination_callbacks;
    }

    LOG_DEBUG("Dispatching {} termination callbacks for process {}", callbacks.size(), pid);
    for (const CallbackRef &callback : callbacks) {
        const ThreadStatePtr owner = get_thread(callback->thread_id);
        if (owner) {
            LOG_DEBUG("Waiting for termination callback {} on thread {} for process {}",
                callback->uid, callback->thread_id, pid);
            owner->notify_callback_and_wait(*callback, pid);
            LOG_DEBUG("Termination callback {} completed for process {}", callback->uid, pid);
        } else {
            LOG_DEBUG("Skipping termination callback {} for process {}: owner thread {} has exited",
                callback->uid, pid, callback->thread_id);
        }
    }

    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto state = thread_address_spaces.find(&mem);
        if (state == thread_address_spaces.end()) {
            termination_callbacks_cond.notify_all();
            return false;
        }
        state->second.termination_callbacks_notified = true;
        state->second.termination_callbacks_dispatching = false;
    }
    termination_callbacks_cond.notify_all();
    return true;
}

std::optional<SceSelfAuthInfo> KernelState::get_process_self_auth_info(SceUID pid) {
    const std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[_, process] : thread_address_spaces) {
        if (process.identity && process.identity->pid == pid)
            return process.identity->self_auth_info;
    }
    return std::nullopt;
}

ObjectStore *KernelState::get_process_object_store(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (&mem == primary_address_space)
        return &obj_store;
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || !it->second.identity || it->second.stopping)
        return nullptr;
    if (!it->second.object_store)
        it->second.object_store = std::make_unique<ObjectStore>();
    return it->second.object_store.get();
}

std::optional<uint64_t> KernelState::process_elapsed_time_at(MemState &mem, uint64_t clock_tick) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || (&mem != primary_address_space && !it->second.identity)) {
        LOG_ERROR("Cannot get process time for an unregistered address space");
        return std::nullopt;
    }
    const uint64_t origin = it->second.start_tick;
    if (clock_tick < origin) {
        LOG_ERROR("Cannot get process time before process creation");
        return std::nullopt;
    }
    return clock_tick - origin;
}

bool KernelState::set_libc_dso_handle_main(MemState &mem, Ptr<void> handle) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || !it->second.identity || it->second.stopping) {
        LOG_ERROR("Cannot set libc main DSO handle for an unregistered or stopping process");
        return false;
    }
    it->second.libc_dso_handle_main = handle;
    return true;
}

std::optional<Ptr<void>> KernelState::get_libc_dso_handle_main(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || !it->second.identity)
        return std::nullopt;
    return it->second.libc_dso_handle_main;
}

bool KernelState::register_libc_exit_handler(MemState &mem, LibcExitHandler handler) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || !it->second.identity || it->second.stopping || !handler.function) {
        LOG_ERROR("Cannot register libc exit handler for an unregistered or stopping process, or with a null function");
        return false;
    }
    it->second.libc_exit_handlers.push_back(handler);
    if (!it->second.libc_exit_warning_logged) {
        LOG_WARN("Libc exit handlers are registered for process {}, but automatic process finalization is not implemented", it->second.identity->pid);
        it->second.libc_exit_warning_logged = true;
    }
    return true;
}

std::optional<LibcExitHandler> KernelState::take_libc_exit_handler(MemState &mem, Ptr<void> dso) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_address_spaces.find(&mem);
    if (it == thread_address_spaces.end() || !it->second.identity)
        return std::nullopt;
    auto &handlers = it->second.libc_exit_handlers;
    for (size_t i = handlers.size(); i > 0; --i) {
        if (!dso || handlers[i - 1].dso.address() == dso.address()) {
            const auto handler = handlers[i - 1];
            handlers.erase(handlers.begin() + (i - 1));
            return handler;
        }
    }
    return std::nullopt;
}

void KernelState::set_thread_tls_info(MemState &mem, ThreadTlsInfo info) {
    const std::lock_guard<std::mutex> lock(mutex);
    thread_tls_by_memory.insert_or_assign(&mem, info);
    if (&mem == primary_address_space) {
        tls_address = info.address;
        tls_psize = info.initialized_size;
        tls_msize = info.total_size;
    }
}

ThreadTlsInfo KernelState::get_thread_tls_info(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = thread_tls_by_memory.find(&mem);
    if (it != thread_tls_by_memory.end())
        return it->second;
    if (&mem == primary_address_space)
        return { tls_address, tls_psize, tls_msize };
    return {};
}

void KernelState::clear_thread_tls_info(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    thread_tls_by_memory.erase(&mem);
    if (&mem == primary_address_space) {
        tls_address = Ptr<const void>(0);
        tls_psize = 0;
        tls_msize = 0;
    }
}

Address KernelState::get_thread_return_code(MemState &mem) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto existing = thread_return_code_by_memory.find(&mem);
    if (existing != thread_return_code_by_memory.end())
        return existing->second.get();

    const Address address = alloc(mem, 4, "halt_instruction");
    if (!address) {
        LOG_ERROR("Failed to allocate thread return code in guest memory");
        return 0;
    }
    auto entry = thread_return_code_by_memory.try_emplace(&mem).first;
    entry->second = Block(address, [&mem](Address addr) { free(mem, addr); });
    const auto code = entry->second.get_ptr<uint16_t>().get(mem);
    code[0] = 0xBF00; // NOP
    code[1] = 0xBF30; // WFI
    return address;
}

bool KernelState::release_thread_address_space(MemState &mem) {
    SceUID pid = 0;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto state = thread_address_spaces.find(&mem);
        if (state == thread_address_spaces.end() || !state->second.stopping || state->second.creating != 0 || state->second.releasing) {
            LOG_ERROR("Cannot release a thread address space before it is stopped or while it is already releasing");
            return false;
        }
        for (const auto &[_, thread] : threads) {
            if (&thread->cpu->mem == &mem) {
                LOG_ERROR("Cannot release thread resources while threads still belong to the address space");
                return false;
            }
        }
        state->second.releasing = true;
        pid = state->second.identity ? state->second.identity->pid : 0;
    }

    if (!notify_process_termination_callbacks(mem) || unload_process_modules(*this, mem) < 0) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto state = thread_address_spaces.find(&mem);
        if (state != thread_address_spaces.end())
            state->second.releasing = false;
        return false;
    }

    objects.close_msg_pipes_for_process<MsgPipe>(pid, 0);

    std::unique_lock<std::mutex> lock(mutex);
    const auto state = thread_address_spaces.find(&mem);
    if (state == thread_address_spaces.end() || !state->second.stopping || !state->second.releasing || state->second.creating != 0) {
        LOG_ERROR("Cannot finish releasing a thread address space after termination callbacks");
        return false;
    }
    for (const auto &[_, thread] : threads) {
        if (&thread->cpu->mem == &mem) {
            LOG_ERROR("Cannot release thread resources while threads still belong to the address space");
            state->second.releasing = false;
            return false;
        }
    }
    for (const auto &[_, module] : loaded_modules) {
        if (module->address_space == &mem) {
            LOG_ERROR("Cannot release address space while module {} is still loaded", module->info.modid);
            state->second.releasing = false;
            return false;
        }
    }
    objects.close_semaphore_references_for_process(pid, 0);
    objects.remove_if<LwCond>([&](const LwCond &condition) { return condition.address_space == &mem; }, 0);
    objects.remove_if<HeavyCond>([&](const HeavyCond &condition) { return condition.address_space == &mem; }, 0);
    objects.remove_if<LwMutex>([&](const LwMutex &mutex) { return mutex.address_space == &mem; }, 0);
    objects.remove_if<HeavyMutex>([&](const HeavyMutex &mutex) { return mutex.address_space == &mem; }, 0);
    objects.remove_if<Semaphore>([&](const Semaphore &semaphore) { return semaphore.address_space == &mem; }, 0);
    objects.remove_if<ProcEventHandlerObject>([&](const ProcEventHandlerObject &handler) { return handler.address_space == &mem; }, 0);
    for (const SceUID uid : state->second.threadmgr_process_resources) {
        if (objects.find<EventFlag>(uid))
            objects.remove<EventFlag>(uid, 0, pid);
        else if (objects.find<HeavyMutex>(uid))
            objects.remove<HeavyMutex>(uid, 0, pid);
        else if (objects.find<Semaphore>(uid))
            objects.remove<Semaphore>(uid, 0, pid);
        else
            objects.erase(uid);
    }
    std::erase_if(codec_blocks, [&](const auto &entry) { return entry.second.address_space == &mem; });
    thread_return_code_by_memory.erase(&mem);
    ipmi_objects_by_memory.erase(&mem);
    process_local_storage.clear(mem);
    thread_tls_by_memory.erase(&mem);
    loaded_sysmodules.erase(&mem);
    loaded_internal_sysmodules.erase(&mem);
    {
        const std::lock_guard<std::mutex> param_lock(process_param_mutex);
        process_params.erase(&mem);
        process_libc_exports.erase(&mem);
    }
    if (!state->second.libc_exit_handlers.empty())
        LOG_WARN("Discarding {} libc exit handlers during process teardown; automatic process finalization is not implemented", state->second.libc_exit_handlers.size());
    secondary_libkernel_addresses.erase(&mem);
    thread_address_spaces.erase(state);
    lock.unlock();
    {
        const auto sysmem = obj_store.get_or_create<SysmemState>();
        const std::lock_guard<std::mutex> sysmem_lock(sysmem->mutex);
        std::erase_if(sysmem->heaps, [&](const auto &entry) { return entry.second.mem == &mem; });
    }
    {
        const std::lock_guard<std::mutex> export_lock(export_nids_mutex);
        module_uid_by_nid.erase(&mem);
        module_uid_layers.erase(&mem);
        secondary_module_bindings.erase(&mem);
    }
    return true;
}

void KernelState::set_memory_watch(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &thread : threads) {
        auto &cpu = *thread.second->cpu;
        if (enabled != cpu.get_log_mem()) {
            if (enabled)
                cpu.set_log_mem(true);
            else
                cpu.set_log_mem(false);
        }
    }
}

void KernelState::invalidate_jit_cache(MemState &mem, Address start, size_t length) {
    if (!length)
        return;
    const uint64_t end = uint64_t(start) + std::min<uint64_t>(length, (uint64_t{ 1 } << 32) - start);
    const uint64_t shared_begin = std::max<uint64_t>(start, USER_SHARED_BASE);
    const uint64_t shared_end = std::min<uint64_t>(end, uint64_t(USER_SHARED_BASE) + MiB(256));
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[_, thread] : threads) {
        if (&thread->cpu->mem == &mem) {
            thread->cpu->invalidate_jit_cache(start, static_cast<size_t>(end - start));
        } else if (shared_begin < shared_end) {
            thread->cpu->invalidate_jit_cache(static_cast<Address>(shared_begin), shared_end - shared_begin);
        }
    }
}

void KernelState::random_numbers(std::span<uint64_t> out) {
    const std::lock_guard<std::mutex> lock(random_mutex);
    // By reference, so the shared generator advances
    std::ranges::generate(out, std::ref(random_generator));
}

uint64_t KernelState::process_time() const {
    return util::steady_time_us() - process_start;
}

uint64_t KernelState::process_time_at(uint64_t time) const {
    return time - process_start;
}

void KernelState::invalidate_jit_cache(Address start, size_t length) {
    if (primary_address_space)
        invalidate_jit_cache(*primary_address_space, start, length);
}

ThreadStateRef KernelState::get_thread(SceUID thread_id) {
    // A deleted thread stays in threads until its host thread ends, but it left the object table
    return objects.find<ThreadState>(thread_id);
}

std::optional<SceUID> KernelState::get_thread_process_id(SceUID thread_id) {
    const ThreadStatePtr thread = get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("Cannot get process ID for unknown thread {}", thread_id);
        return std::nullopt;
    }
    const auto identity = get_process_identity(thread->cpu->mem);
    if (!identity) {
        LOG_ERROR("Cannot get process ID for thread {}: no process identity", thread_id);
        return std::nullopt;
    }
    return identity->pid;
}

SceInt32 KernelState::check_primary_address_space_access(SceUID thread_id, const char *operation) {
    const ThreadStatePtr caller = get_thread(thread_id);
    if (!caller) {
        LOG_ERROR("Cannot use {} from unknown thread {}", operation, thread_id);
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    if (&caller->cpu->mem != primary_address_space) {
        LOG_ERROR("{} for a secondary address space is not implemented", operation);
        return SCE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    return SCE_KERNEL_OK;
}

SceInt32 KernelState::check_primary_process_target(SceUID thread_id, SceUID target_pid, const char *operation) {
    if (const SceInt32 error = check_primary_address_space_access(thread_id, operation))
        return error;
    const std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[mem, state] : thread_address_spaces) {
        if (state.identity && state.identity->pid == target_pid && mem != primary_address_space) {
            LOG_ERROR("{} targeting secondary process {} is not implemented", operation, target_pid);
            return SCE_KERNEL_ERROR_NOT_IMPLEMENTED;
        }
    }
    return SCE_KERNEL_OK;
}

SceInt32 KernelState::check_primary_module_loader(SceUID thread_id) {
    return check_primary_address_space_access(thread_id, "Module loading");
}

ThreadStatePtr KernelState::create_process_main_thread(MemState &mem, const char *name, Ptr<const void> entry_point) {
    SceInt32 priority = SCE_KERNEL_DEFAULT_PRIORITY_USER;
    SceInt32 stack_size = SCE_KERNEL_STACK_SIZE_USER_MAIN;
    SceInt32 affinity = SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT;
    const auto *process_param = get_process_param(mem).get(mem);
    if (process_param) {
        const auto priority_ptr = Ptr<int32_t>(process_param->main_thread_priority);
        if (priority_ptr)
            priority = *priority_ptr.get(mem);
        const auto stack_size_ptr = Ptr<int32_t>(process_param->main_thread_stacksize);
        if (stack_size_ptr && *stack_size_ptr.get(mem))
            stack_size = *stack_size_ptr.get(mem);
        const auto affinity_ptr = Ptr<SceInt32>(process_param->main_thread_cpu_affinity_mask);
        if (affinity_ptr)
            affinity = *affinity_ptr.get(mem);
    }
    if (affinity == SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT)
        affinity = SCE_KERNEL_CPU_MASK_USER_ALL;
    const auto thread = create_thread(mem, name, entry_point, priority, affinity, stack_size, 0);
    if (!thread) {
        LOG_ERROR("Failed to create main thread for process {}: {}", name, log_hex(thread.error()));
        return nullptr;
    }
    return *thread;
}

SceInt32 KernelState::start_process_main_thread(const ThreadStatePtr &thread, std::span<const std::string> args) {
    if (!thread) {
        LOG_ERROR("Cannot start a process without its main thread");
        return SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
    }
    size_t size = 0;
    for (const auto &arg : args) {
        if (arg.size() >= static_cast<size_t>(thread->stack_size) || size >= static_cast<size_t>(thread->stack_size) - arg.size()) {
            LOG_ERROR("Process arguments exceed the main thread stack");
            return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
        }
        size += arg.size() + 1;
    }
    if (size && (size + 7) / 8 * 8 >= static_cast<size_t>(thread->stack_size)) {
        LOG_ERROR("Process arguments leave no main thread stack space");
        return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
    }
    if (!size)
        return thread->start(0, Ptr<void>{});

    MemState &mem = thread->cpu->mem;
    const Address address = alloc(mem, static_cast<uint32_t>(size), "arg");
    if (!address) {
        LOG_ERROR("Failed to allocate process arguments");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    Block allocation(address, [&mem](Address addr) { free(mem, addr); });
    auto *output = allocation.get_ptr<char>().get(mem);
    for (const auto &arg : args) {
        std::memcpy(output, arg.c_str(), arg.size() + 1);
        output += arg.size() + 1;
    }
    return thread->start(static_cast<SceSize>(size), Ptr<void>(address));
}

ProcessStartResult KernelState::start_process(MemState &mem, const char *name, SceUID main_module_id, std::span<const std::string> args,
    const std::function<void(const ThreadStatePtr &)> &on_main_created,
    const std::function<bool(KernelModule &)> &start_module,
    const std::function<void(const ThreadStatePtr &)> &on_preloaded_modules_started) {
    const auto modules = get_process_start_modules(mem, main_module_id);
    if (!modules)
        return ProcessStartResult::MainModuleUnavailable;
    const auto main_thread = create_process_main_thread(mem, name, modules->main.module()->info.start_entry);
    if (!main_thread) {
        LOG_ERROR("Failed to create main thread for process {}", name);
        return ProcessStartResult::MainThreadCreationFailed;
    }
    on_main_created(main_thread);
    for (const auto &module : modules->preloaded) {
        const auto lease = acquire_module_start(mem, module);
        if (!lease) {
            LOG_WARN("Skipping preloaded module {} because it is no longer loaded", module->info.modid);
            continue;
        }
        if (!start_module(*module)) {
            main_thread->remove();
            return ProcessStartResult::PreloadModuleStartFailed;
        }
    }
    on_preloaded_modules_started(main_thread);
    const SceInt32 result = start_process_main_thread(main_thread, args);
    if (result < 0) {
        LOG_ERROR("Failed to start main thread for process {}: {}", name, log_hex(result));
        main_thread->remove();
        return ProcessStartResult::MainThreadStartFailed;
    }
    return ProcessStartResult::Success;
}

SceInt32 KernelState::run_module_entry(const KernelModule &module, bool start, SceSize args, Ptr<const void> argp) {
    const auto entry = start ? module.info.start_entry : module.info.stop_entry;
    if (!entry)
        return SCE_KERNEL_OK;

    const auto created_thread = create_thread(*module.address_space, module.info.module_name, entry,
        SCE_KERNEL_DEFAULT_PRIORITY_USER, SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT, SCE_KERNEL_STACK_SIZE_USER_MAIN, 0);
    if (!created_thread) {
        LOG_ERROR("Failed to create {} thread for module {}: {}", start ? "start" : "stop", module.info.module_name, log_hex(created_thread.error()));
        return created_thread.error();
    }
    const auto thread = *created_thread;
    const auto start_result = thread->start_and_wait(args, argp.cast<void>());
    const SceInt32 result = start_result ? static_cast<SceInt32>(*start_result) : start_result.error();
    if (start && result != SCE_KERNEL_OK && !is_primary_address_space(*module.address_space)) {
        objects.remove_if<LwCond>([&](const LwCond &condition) {
            return condition.address_space == module.address_space && condition.creator_thread == thread->id;
        },
            thread->id);
        objects.remove_if<HeavyCond>([&](const HeavyCond &condition) {
            return condition.address_space == module.address_space && condition.creator_thread == thread->id;
        },
            thread->id);
        objects.remove_if<LwMutex>([&](const LwMutex &mutex) {
            return mutex.address_space == module.address_space && mutex.creator_thread == thread->id;
        },
            thread->id);
        objects.remove_if<HeavyMutex>([&](const HeavyMutex &mutex) {
            return mutex.address_space == module.address_space && mutex.creator_thread == thread->id;
        },
            thread->id);
        objects.remove_if<Semaphore>([&](const Semaphore &semaphore) {
            return semaphore.address_space == module.address_space && semaphore.creator_thread == thread->id;
        },
            thread->id);
    }
    thread->remove();
    return result;
}

ThreadStatePtr KernelState::create_thread_from_caller(const ThreadStatePtr &caller, const char *name, Ptr<const void> entry_point, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr) {
    if (!caller) {
        LOG_ERROR("Cannot create a thread without a caller");
        return nullptr;
    }
    const auto thread = create_thread(caller->cpu->mem, name, entry_point, init_priority, affinity_mask, stack_size, attr);
    return thread ? *thread : nullptr;
}

std::expected<ThreadStateRef, SceInt32> KernelState::create_thread(MemState &mem, std::string_view name, ThreadEntry entry, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr) {
    ThreadAddressSpaceState *space_state;
    bool is_game_budget = false;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        auto &state = thread_address_spaces[&mem];
        if (process_exiting || state.stopping) {
            LOG_ERROR("Cannot create thread '{}' in a stopping address space", name);
            return std::unexpected(SCE_KERNEL_ERROR_ERROR);
        }
        is_game_budget = state.identity && state.identity->is_game_budget();
        ++state.creating;
        space_state = &state;
    }
    const auto finish_creation = [&] {
        const std::lock_guard<std::mutex> lock(mutex);
        --space_state->creating;
        thread_deleted_cond.notify_all();
    };
    const Address return_code = get_thread_return_code(mem);
    if (!return_code) {
        finish_creation();
        return std::unexpected(SCE_KERNEL_ERROR_ERROR);
    }
    const SceUID id = get_next_uid();
    const int allocated_core = corenum_allocator.new_corenum();
    if (allocated_core < 0)
        LOG_ERROR("Out of core number to allocate, use 0");
    const int core_num = std::max(allocated_core, 0);
    CPUStatePtr cpu = init_cpu(cpu_opt, id, static_cast<std::size_t>(core_num), mem);
    if (!cpu) {
        LOG_ERROR("Failed to initialize CPU state for thread '{}'", name);
        if (allocated_core >= 0)
            corenum_allocator.free_corenum(allocated_core);
        finish_creation();
        return std::unexpected(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    // A guest function the kernel calls returns to the halt instruction, in Thumb mode
    cpu->return_pc = return_code | arm::THUMB_BIT;
    cpu->set_log_code(debugger.watch_code);
    cpu->set_log_mem(debugger.watch_memory);
    ThreadStateRef thread = Ref<ThreadState>::make(id, *this, mem, std::move(cpu), name, std::move(entry), init_priority, is_game_budget, affinity_mask, stack_size, attr);
    if (const SceInt32 error = thread->make_memory(get_thread_tls_info(mem))) {
        if (allocated_core >= 0)
            corenum_allocator.free_corenum(allocated_core);
        thread = nullptr;
        finish_creation();
        return std::unexpected(error);
    }

    {
        const std::lock_guard<std::mutex> lock(mutex);
        threads.emplace(thread->id, thread);
        objects.add(thread, thread->id);
        // A new thread starts with the debugger's hold every thread has, and sees the pause too
        thread->set_suspended(threads_suspended);
        if (process_exiting || space_state->stopping)
            thread->remove();
    }

    ThreadParams params;
    params.kernel = this;
    params.thread = thread;
    params.allocated_core = allocated_core;

    params.host_may_destroy_params = SDL_CreateSemaphore(0);
    const auto host_start_failed = [&] {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            thread->remove();
            threads.erase(id);
        }
        if (allocated_core >= 0)
            corenum_allocator.free_corenum(allocated_core);
        params.thread = nullptr;
        thread = nullptr;
        finish_creation();
    };
    if (!params.host_may_destroy_params) {
        LOG_ERROR("Failed to create thread startup semaphore: {}", SDL_GetError());
        host_start_failed();
        return std::unexpected(SCE_KERNEL_ERROR_ERROR);
    }
    SDL_Thread *host_thread = SDL_CreateThread(&thread_function, thread->name, &params);
    if (!host_thread) {
        LOG_ERROR("Failed to create host thread: {}", SDL_GetError());
        SDL_DestroySemaphore(params.host_may_destroy_params);
        host_start_failed();
        return std::unexpected(SCE_KERNEL_ERROR_ERROR);
    }
    SDL_DetachThread(host_thread);
    SDL_WaitSemaphore(params.host_may_destroy_params);
    SDL_DestroySemaphore(params.host_may_destroy_params);

    finish_creation();
    return thread;
}

static Ptr<Ptr<void>> thread_tls_addr(const ThreadStateRef &thread, SceUID thread_id, int key) {
    if (!thread) {
        LOG_ERROR("Cannot get TLS address for unknown thread {}", thread_id);
        return {};
    }
    if (key < 0 || key >= SCE_KERNEL_TLS_KEY_COUNT) {
        LOG_ERROR("TLS slot index {} is out of range for thread {}", key, thread_id);
        return {};
    }
    return thread->tls_key_addr(key);
}

Ptr<Ptr<void>> KernelState::get_thread_tls_addr(MemState &mem, SceUID thread_id, int key) {
    const ThreadStateRef thread = get_thread(thread_id);
    if (thread && &thread->cpu->mem != &mem) {
        LOG_ERROR("Cannot get TLS address for thread {} from another address space", thread_id);
        return {};
    }
    return thread_tls_addr(thread, thread_id, key);
}

Ptr<Ptr<void>> KernelState::get_thread_tls_addr(SceUID thread_id, int key) {
    return thread_tls_addr(get_thread(thread_id), thread_id, key);
}

void KernelState::remove_threads() {
    // In UID order, finding the next thread with mutex held. A thread created meanwhile sees
    // process_exiting and deletes itself.
    SceUID last = std::numeric_limits<SceUID>::min();
    while (true) {
        ThreadStateRef thread;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = threads.upper_bound(last);
            if (it == threads.end())
                return;
            last = it->first;
            thread = it->second;
        }
        thread->remove();
    }
}

void KernelState::request_process_exit(int res, std::optional<AppLaunchRequest> relaunch) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (std::exchange(process_exiting, true))
            return;
    }
    remove_threads();
    if (process_exit_callback)
        process_exit_callback(res, std::move(relaunch));
}

void KernelState::set_process_debug_suspend_hook(MemState &mem, Address hook, Address argument) {
    const std::lock_guard lock(guest_callback_mutex);
    process_debug_suspend_hook = { &mem, hook, argument };
}

void KernelState::set_process_delete_callback(MemState &mem, Address callback) {
    const std::lock_guard lock(guest_callback_mutex);
    process_delete_callback = { &mem, callback, 0 };
}

SceInt32 KernelState::request_process_exit(SceUID caller_id, int res, std::optional<AppLaunchRequest> relaunch) {
    if (const SceInt32 error = check_primary_address_space_access(caller_id, "Process exit"))
        return error;
    if (!process_exit_callback) {
        LOG_ERROR("Cannot request process exit without a session callback");
        return SCE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    process_exit_callback(res, std::move(relaunch));
    return SCE_KERNEL_OK;
}

void KernelState::stop_threads_in_address_space(MemState &mem) {
    std::unique_lock<std::mutex> lock(mutex);
    auto &state = thread_address_spaces[&mem];
    state.stopping = true;
    thread_deleted_cond.wait(lock, [&] { return state.creating == 0; });
    for (auto &[_, thread] : threads) {
        if (&thread->cpu->mem == &mem)
            thread->remove();
    }
    thread_deleted_cond.wait(lock, [&] {
        for (const auto &[_, thread] : threads) {
            if (&thread->cpu->mem == &mem)
                return false;
        }
        return true;
    });
}

void KernelState::process_exit() {
    std::unique_lock<std::mutex> lock(mutex);
    process_exiting = true;
    thread_deleted_cond.wait(lock, [this] {
        for (const auto &[_, state] : thread_address_spaces) {
            if (state.creating != 0)
                return false;
        }
        return true;
    });
    lock.unlock();
    remove_threads();
    lock.lock();
    thread_deleted_cond.wait(lock, [this] { return threads.empty(); });
}

SceUID KernelState::register_thread_event_handler(ThreadEventHandlerRef handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    thread_event_handlers.push_back(*handler);
    return objects.add(std::move(handler), get_next_uid());
}

bool KernelState::unregister_thread_event_handler(ThreadEventHandler &handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    if (!handler.kernel_link.linked())
        return false;
    handler.deleted = true;
    if (handler.runs == 0)
        thread_event_handlers.remove(handler);
    return true;
}

void KernelState::set_threads_paused(bool paused) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (threads_paused == paused)
        return;
    // Set before the threads see it, so a thread that checks its holds meanwhile already sees it
    threads_paused = paused;
    for (auto &[_, thread] : threads)
        thread->pause_changed();
}

void KernelState::set_threads_suspended(bool suspended) {
    const std::lock_guard<std::mutex> lock(mutex);
    threads_suspended = suspended;
    for (auto &[_, thread] : threads)
        thread->set_suspended(suspended);
}

void KernelState::deinit(MemState &mem) {
    process_exit();
    timers.stop();
    {
        const std::lock_guard lock(guest_callback_mutex);
        for (auto it = driver_callbacks.begin(); it != driver_callbacks.end();) {
            if (it->second.address_space == &mem)
                it = driver_callbacks.erase(it);
            else
                ++it;
        }
        if (process_debug_suspend_hook.address_space == &mem)
            process_debug_suspend_hook = {};
        if (process_delete_callback.address_space == &mem)
            process_delete_callback = {};
    }
    threads.clear();

    {
        const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
        while (!thread_event_handlers.empty())
            thread_event_handlers.remove(thread_event_handlers.front());
    }
    objects.clear();

    loaded_modules.clear();
    sysmodules.records = {};
    sysmodules.ids = {};
    sysmodules.internal_ids = {};

    {
        std::lock_guard<std::mutex> lock(export_nids_mutex);
        export_nids.clear();
        export_nids_by_lib.clear();
        export_nid_owners.clear();
        var_stubs.clear();
        libraries = nullptr;
        func_binding_infos.clear();
        var_binding_infos.clear();
        variable_stubs.clear();
        variable_exports.clear();
        hle_variable_allocations.clear();
        module_uid_by_nid.clear();
        module_uid_layers.clear();
        secondary_module_bindings.clear();
    }

    corenum_allocator.alloc.reset();
    corenum_allocator.alloc.set_maximum(0);
    sched.reset();

    thread_tls_by_memory.clear();

    tls_address = Ptr<const void>(0);
    tls_psize = 0;
    tls_msize = 0;
    {
        const std::lock_guard<std::mutex> event_lock(thread_event_mutex);
        thread_event_start = {};
        thread_event_end = {};
    }

    codec_blocks.clear();

    if (halt_instruction)
        deallocate(mem, std::exchange(halt_instruction, 0));

    process_param = nullptr;
    objects.any_uid_kind = false;
    client_vtable = Ptr<void>(0);
    shellsvc_client = Ptr<Address>(0);
    libc_dso_handle_main = Ptr<void>(0);

    thread_return_code_by_memory.clear();
    ipmi_objects_by_memory.clear();
    process_local_storage.clear();
    for (const auto &[_, state] : thread_address_spaces) {
        if (!state.libc_exit_handlers.empty())
            LOG_WARN("Discarding {} libc exit handlers during session shutdown; automatic process finalization is not implemented", state.libc_exit_handlers.size());
    }
    thread_address_spaces.clear();
    obj_store.clear();

    {
        const std::lock_guard<std::mutex> lock(process_param_mutex);
        process_params.clear();
        process_libc_exports.clear();
    }
    primary_address_space = nullptr;
    debugger.deinit();

    next_uid = 1;
    next_process_id = 1;

    threads_paused = false;
    process_exiting = false;
}

void KernelModule::set_state(ModuleState new_state) {
    state = new_state;
    switch (new_state) {
    case ModuleState::loaded:
    case ModuleState::starting:
        info.state = SCE_KERNEL_MODULE_STATE_READY;
        break;
    case ModuleState::resident:
        info.state = SCE_KERNEL_MODULE_STATE_STARTED;
        break;
    default:
        info.state = SCE_KERNEL_MODULE_STATE_ENDED;
        break;
    }
}

SceKernelModulePtr KernelState::find_module(const MemState &mem, SceUID module_id) {
    const auto lock = std::lock_guard(mutex);
    const auto it = loaded_modules.find(module_id);
    return it != loaded_modules.end() && it->second->address_space == &mem ? it->second : nullptr;
}

std::optional<ProcessStartModules> KernelState::get_process_start_modules(const MemState &mem, SceUID main_module_id) {
    const std::lock_guard<std::mutex> linker_lock(module_linker_mutex);
    const std::lock_guard<std::mutex> lock(mutex);
    const auto main = loaded_modules.find(main_module_id);
    if (main == loaded_modules.end() || main->second->address_space != &mem) {
        LOG_ERROR("Cannot start process: main module {} is not loaded in its address space", main_module_id);
        return std::nullopt;
    }
    ProcessStartModules result{ ModuleStartLease(main->second), {} };
    for (const auto &[uid, module] : loaded_modules) {
        if (uid != main_module_id && module->address_space == &mem && module->state != ModuleState::resident)
            result.preloaded.push_back(module);
    }
    return result;
}

std::optional<ModuleStartLease> KernelState::acquire_module_start(const MemState &mem, const SceKernelModulePtr &module) {
    if (!module) {
        LOG_ERROR("Cannot start a null module");
        return std::nullopt;
    }
    const std::lock_guard<std::mutex> linker_lock(module_linker_mutex);
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = loaded_modules.find(module->info.modid);
    if (it == loaded_modules.end() || it->second != module || module->address_space != &mem)
        return std::nullopt;
    return ModuleStartLease(module);
}

SceKernelModulePtr KernelState::find_module_by_path(const MemState &mem, const std::string &path) {
    const auto lock = std::lock_guard(mutex);
    for (const auto &[_, module] : loaded_modules) {
        if (module->address_space == &mem && path == module->info.path)
            return module;
    }
    return nullptr;
}

SceKernelModulePtr KernelState::find_module_by_addr(const MemState &mem, Address address) {
    const auto lock = std::lock_guard(mutex);
    for (auto &[_, mod] : loaded_modules) {
        if (mod->address_space != &mem)
            continue;
        for (auto &seg : mod->info.segments) {
            if (!seg.size)
                continue;
            if (seg.vaddr.address() <= address && address <= seg.vaddr.address() + seg.memsz) {
                return mod;
            }
        }
    }
    return nullptr;
}

std::optional<SceKernelModuleInfo> KernelState::find_module_by_addr(Address address) {
    const auto lock = std::lock_guard(mutex);
    for (const auto &[_, mod] : loaded_modules) {
        for (const auto &seg : mod->info.segments) {
            if (seg.size && seg.vaddr.address() <= address && address <= seg.vaddr.address() + seg.memsz)
                return mod->info;
        }
    }
    return std::nullopt;
}

bool KernelState::is_read_only_module_range(const MemState &mem, Address address, uint32_t size) {
    const auto lock = std::lock_guard(mutex);
    const uint64_t end = static_cast<uint64_t>(address) + size;
    for (const auto &[_, mod] : loaded_modules) {
        if (mod->address_space != &mem)
            continue;
        for (const auto &seg : mod->info.segments) {
            const uint64_t seg_start = seg.vaddr.address();
            if (address < seg_start + seg.memsz && seg_start < end && !(seg.perms & MODULE_SEGMENT_PERM_W))
                return true;
        }
    }
    return false;
}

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

#include <kernel/load_self.h>
#include <kernel/memory.h>
#include <kernel/relocation.h>
#include <kernel/state.h>
#include <kernel/types.h>

#include <cpu/arm.h>
#include <mem/functions.h>
#include <mem/shared_memory.h>
#include <nids/functions.h>
#include <util/align.h>
#include <util/fs.h>
#include <util/log.h>

#include <util/elf.h>
// clang-format off
#define SCE_ELF_DEFS_TARGET
#include <sce-elf-defs.h>
#undef SCE_ELF_DEFS_TARGET
// clang-format on
#include <miniz.h>
#include <self.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

static constexpr uint32_t NID_MODULE_STOP = 0x79F8E492;
static constexpr uint32_t NID_MODULE_EXIT = 0x913482A9;
static constexpr uint32_t NID_MODULE_START = 0x935CD196;
static constexpr uint32_t NID_MODULE_INFO = 0x6C2224BA;
static constexpr uint32_t NID_SYSLYB = 0x936c8a78;
static constexpr uint32_t NID_PROCESS_PARAM = 0x70FBA1E7;
static constexpr uint32_t NID_MODULE_START_THREAD_PARAM = 0x1A9822A4;
static constexpr uint32_t NID_MODULE_STOP_THREAD_PARAM = 0xD20886EB;

static constexpr bool LOG_MODULE_LOADING = false;

// The name of the memory block of a module's segment
static constexpr std::string_view SEGMENT_BLOCK_NAME = "SceModuleMgrUserTextData";
// The bytes with no memory below and above a relocatable app's code. Vita3K takes one page each, the
// same on every run.
static constexpr SceSize CODE_EXTRA_SIZE = GUEST_PAGE_SIZE;

static void invalidate_module_code(KernelState &kernel, MemState &mem, Address address, size_t size) {
    kernel.invalidate_jit_cache(mem, address, size);
}

struct VarImportsHeader {
    uint32_t unk : 4; // Must be zero
    uint32_t reloc_data_size : 24; // Size of Relocation data in bytes, includes this header.
    uint32_t unk2 : 4; // Must be zero
};
static_assert(sizeof(VarImportsHeader) == sizeof(uint32_t));

// The fields of an import entry of either size
struct ImportEntry {
    uint32_t library_nid;
    Address library_name;
    uint16_t version;
    uint16_t attr;
    size_t func_count;
    const uint32_t *func_nids;
    const Ptr<uint32_t> *func_entries;
    size_t var_count;
    const uint32_t *var_nids;
    const Ptr<uint32_t> *var_entries;
};

static ImportEntry read_import(const MemState &mem, const sce_module_imports_raw &imports) {
    assert(imports.num_syms_tls_vars == 0);
    ImportEntry entry{ 0, 0, imports.version, imports.flags, imports.num_syms_funcs, nullptr, nullptr, imports.num_syms_vars, nullptr, nullptr };
    if (imports.size == 0x24) {
        const auto &short_imports = reinterpret_cast<const sce_module_imports_short_raw &>(imports);
        entry.library_nid = short_imports.library_nid;
        entry.library_name = short_imports.library_name;
        entry.func_nids = Ptr<const uint32_t>(short_imports.func_nid_table).get(mem);
        entry.func_entries = Ptr<Ptr<uint32_t>>(short_imports.func_entry_table).get(mem);
        entry.var_nids = Ptr<const uint32_t>(short_imports.var_nid_table).get(mem);
        entry.var_entries = Ptr<Ptr<uint32_t>>(short_imports.var_entry_table).get(mem);
    } else if (imports.size == 0x34) {
        entry.library_nid = imports.library_nid;
        entry.library_name = imports.library_name;
        entry.func_nids = Ptr<const uint32_t>(imports.func_nid_table).get(mem);
        entry.func_entries = Ptr<Ptr<uint32_t>>(imports.func_entry_table).get(mem);
        entry.var_nids = Ptr<const uint32_t>(imports.var_nid_table).get(mem);
        entry.var_entries = Ptr<Ptr<uint32_t>>(imports.var_entry_table).get(mem);
    } else
        entry.func_count = entry.var_count = 0;
    return entry;
}

static const sce_module_imports_raw *next_import(const sce_module_imports_raw *imports) {
    return reinterpret_cast<const sce_module_imports_raw *>(reinterpret_cast<const uint8_t *>(imports) + imports->size);
}

static const sce_module_info_raw &module_info_of(const MemState &mem, const KernelModule &module) {
    return *reinterpret_cast<const sce_module_info_raw *>(module.info_segment_address.get(mem) + module.info_offset);
}

static ImportEntry apply_import_snapshot(ImportEntry import, const ModuleImportSnapshot &snapshot) {
    if (snapshot.function_nids.size() != import.func_count || snapshot.function_entries.size() != import.func_count
        || snapshot.variable_nids.size() != import.var_count || snapshot.variable_entries.size() != import.var_count)
        return import;
    import.library_nid = snapshot.library_nid;
    import.func_nids = snapshot.function_nids.data();
    import.func_entries = snapshot.function_entries.data();
    import.var_nids = snapshot.variable_nids.data();
    import.var_entries = snapshot.variable_entries.data();
    return import;
}

// The reference table of a variable import, after its header
static void var_references(const MemState &mem, Ptr<uint32_t> entry, void *&references, uint32_t &size) {
    VarImportsHeader *const var_reloc_header = entry.cast<VarImportsHeader>().get(mem);
    references = static_cast<void *>(var_reloc_header + 1);
    size = (var_reloc_header->reloc_data_size > sizeof(VarImportsHeader)) ? (var_reloc_header->reloc_data_size - sizeof(VarImportsHeader)) : 0;
}

// The stub word every import of a variable that no library exports points at
static Address var_stub(KernelState &kernel, MemState &mem, uint32_t nid) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    if (const auto it = bindings.variable_stubs.find(nid); it != bindings.variable_stubs.end())
        return it->second;
    constexpr uint32_t STUB_SYMVAL = 0xDEADBEEF;
    LOG_TRACE("\tNID NOT FOUND {} ({}), setting to stub value {}", log_hex(nid), import_name(nid), log_hex(STUB_SYMVAL));
    const std::string alloc_name = fmt::format("Stub var import reloc symval, NID {} ({})", log_hex(nid), import_name(nid));
    const Ptr<uint32_t> stub(alloc(mem, 4, alloc_name));
    *stub.get(mem) = STUB_SYMVAL;
    bindings.variable_stubs.emplace(nid, stub.address());
    return stub.address();
}

static bool load_var_imports(const ImportEntry &import, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem, const KernelModule &module, const ModuleImportSnapshot *snapshot = nullptr) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    for (size_t i = 0; i < import.var_count; ++i) {
        const uint32_t nid = import.var_nids[i];
        const Ptr<uint32_t> entry = import.var_entries[i];

        if (kernel.debugger.log_imports) {
            const char *const name = import_name(nid);
            LOG_DEBUG("\tNID {} ({}). entry: {}, *entry: {}", log_hex(nid), name, entry, log_hex(*entry.get(mem)));
        }

        void *references;
        uint32_t reloc_size;
        var_references(mem, entry, references, reloc_size);

        std::vector<uint32_t> relocation_entries;
        if (snapshot && i < snapshot->variable_relocations.size()) {
            relocation_entries = snapshot->variable_relocations[i];
            reloc_size = static_cast<uint32_t>(relocation_entries.size() * sizeof(uint32_t));
        }
        auto binding = bindings.variable_imports.emplace(nid, VarBindingInfo{ entry, reloc_size, &module, module.module_nid, {}, std::move(relocation_entries) });
        const ExportNids::iterator export_address_it = bindings.exports.find(nid);
        const Address export_address = export_address_it != bindings.exports.end() ? export_address_it->second : var_stub(kernel, mem, nid);

        const void *relocation_data = binding->second.relocation_entries.empty() ? references : binding->second.relocation_entries.data();
        if (reloc_size)
            if (!relocate(relocation_data, reloc_size, segments, mem, true, export_address))
                return false;
    }

    return true;
}

static void unload_var_imports(const ImportEntry &import, KernelState &kernel, const MemState &mem, const KernelModule &module) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    for (size_t i = 0; i < import.var_count; ++i) {
        auto range = bindings.variable_imports.equal_range(import.var_nids[i]);
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second.entry == import.var_entries[i] && it->second.module == &module) {
                bindings.variable_imports.erase(it);
                break;
            }
        }
    }
}

// A stub that no library is linked to calls the HLE function of its NID
static bool is_unlinked(const uint32_t *stub) {
    return stub[0] == arm::ARM_SVC && stub[1] == arm::ARM_MOV_PC_LR;
}

// Points an import stub at a function, or at the HLE function of its NID for address 0
static void write_stub(uint32_t *stub, uint32_t nid, Address address) {
    if (!address) {
        stub[0] = arm::ARM_SVC; // Call our interrupt hook.
        stub[1] = arm::ARM_MOV_PC_LR; // Return to the caller.
        stub[2] = nid; // Our interrupt hook will read this.
    } else {
        stub[0] = arm::encode_arm_inst(arm::Instruction::MOVW, static_cast<uint16_t>(address), arm::REG_IP);
        stub[1] = arm::encode_arm_inst(arm::Instruction::MOVT, static_cast<uint16_t>(address >> 16), arm::REG_IP);
        stub[2] = arm::encode_arm_inst(arm::Instruction::BRANCH, 0, arm::REG_IP);
    }
}

static bool same_name(const MemState &mem, Address name, Address other) {
    if (!name || !other)
        return name == other;
    return strncmp(Ptr<const char>(name).get(mem), Ptr<const char>(other).get(mem), 256) == 0;
}

static const sce_module_exports_raw &entry_of(const MemState &mem, const ExportLibrary &library) {
    return *Ptr<const sce_module_exports_raw>(library.entry).get(mem);
}

static ExportLibrary *find_visible_library(KernelState &kernel, MemState &mem, uint32_t library_nid, Address library_name) {
    if (kernel.is_primary_address_space(mem)) {
        for (ExportLibrary *library = kernel.libraries; library; library = library->next) {
            const auto &entry = entry_of(mem, *library);
            if (entry.library_nid == library_nid && same_name(mem, entry.library_name, library_name))
                return library;
        }
        return nullptr;
    }

    for (auto module_it = kernel.loaded_modules.rbegin(); module_it != kernel.loaded_modules.rend(); ++module_it) {
        const auto &module = module_it->second;
        if (!module || module->address_space != &mem)
            continue;
        for (ExportLibrary &candidate : module->libraries) {
            if (!candidate.registered)
                continue;
            bool hidden = false;
            for (const auto &[_, other_module] : kernel.loaded_modules) {
                if (!other_module || other_module->address_space != &mem)
                    continue;
                for (const ExportLibrary &other : other_module->libraries) {
                    for (const ExportLibrary *older = other.older; older; older = older->older) {
                        if (older == &candidate) {
                            hidden = true;
                            break;
                        }
                    }
                    if (hidden)
                        break;
                }
                if (hidden)
                    break;
            }
            if (hidden)
                continue;
            const auto &entry = entry_of(mem, candidate);
            if (entry.library_nid == library_nid && same_name(mem, entry.library_name, library_name))
                return &candidate;
        }
    }
    return nullptr;
}

// The library an import links to: the first library of the list with its NID and name that isn't
// NOLINK_EXPORT, if its version isn't below the import's
static const ExportLibrary *find_library(KernelState &kernel, MemState &mem, uint32_t library_nid, Address library_name, uint16_t version) {
    ExportLibrary *library = nullptr;
    if (kernel.is_primary_address_space(mem)) {
        library = kernel.libraries;
        while (library) {
            const sce_module_exports_raw &entry = entry_of(mem, *library);
            if ((entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT) || entry.library_nid != library_nid || !same_name(mem, entry.library_name, library_name)) {
                library = library->next;
                continue;
            }
            return entry.version >= version ? library : nullptr;
        }
    } else {
        library = find_visible_library(kernel, mem, library_nid, library_name);
    }
    if (!library)
        return nullptr;
    const sce_module_exports_raw &entry = entry_of(mem, *library);
    if (entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT)
        return nullptr;
    return entry.version >= version ? library : nullptr;
}

// Links a stub to the library the lookup finds for its import, or to the HLE function. An import
// of no library in the list falls back to an export that no library owns.
static void link_stub(KernelState &kernel, MemState &mem, uint32_t nid, FuncBindingInfo &import) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    import.library = find_library(kernel, mem, import.library_nid, import.library_name, import.version);
    Address address = 0;
    if (import.library) {
        const auto it = bindings.library_exports.find(lib_export_key(import.library_nid, nid));
        address = it != bindings.library_exports.end() ? it->second : 0;
    } else if (const auto it = bindings.exports.find(nid); it != bindings.exports.end() && !bindings.export_owners.contains(nid))
        address = it->second;
    write_stub(Ptr<uint32_t>(import.entry_address).get(mem), nid, address);
    invalidate_module_code(kernel, mem, import.entry_address, 3 * sizeof(uint32_t));
}

// Gives each function stub the HLE form until the start links it, and relocates the uses of the
// stubs' addresses
static bool load_func_imports(const ImportEntry &import, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem, const ModuleImportSnapshot *snapshot = nullptr) {
    for (size_t i = 0; i < import.func_count; ++i) {
        const uint32_t nid = import.func_nids[i];
        const Ptr<uint32_t> entry = import.func_entries[i];

        if (kernel.debugger.log_imports) {
            const char *const name = import_name(nid);
            LOG_DEBUG("\tNID {} ({}) at {}", log_hex(nid), name, log_hex(entry.address()));
        }

        uint32_t *const stub = entry.get(mem);
        write_stub(stub, nid, 0);
        if (snapshot && i < snapshot->function_relocations.size()) {
            const auto &relocations = snapshot->function_relocations[i];
            if (!relocations.empty() && !relocate(relocations.data(), static_cast<uint32_t>(relocations.size() * sizeof(uint32_t)), segments, mem, true, entry.address()))
                return false;
        } else if (stub[3]) { // if function's associated reftable exists
            void *references;
            uint32_t reloc_size;
            var_references(mem, Ptr<uint32_t>(stub[3]), references, reloc_size);
            if (reloc_size && !relocate(references, reloc_size, segments, mem, true, entry.address()))
                return false;
        }
    }
    return true;
}

static bool load_imports(const KernelModule &kernel_module, const sce_module_info_raw &module, Ptr<const void> segment_address, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem, bool is_unload = false) {
    const uint8_t *const base = segment_address.cast<const uint8_t>().get(mem);
    const auto *const imports_end = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_end);
    size_t snapshot_index = 0;
    for (const auto *imports = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_top); imports < imports_end; imports = next_import(imports), ++snapshot_index) {
        ImportEntry import = read_import(mem, *imports);
        const ModuleImportSnapshot *snapshot = nullptr;
        if (kernel_module.linkage_snapshot && snapshot_index < kernel_module.linkage_snapshot->imports.size()) {
            snapshot = &kernel_module.linkage_snapshot->imports[snapshot_index];
            import = apply_import_snapshot(import, *snapshot);
        }
        if (kernel.debugger.log_imports)
            LOG_INFO("Loading imports from {}", Ptr<const char>(import.library_name).get(mem));
        if (is_unload) {
            unload_var_imports(import, kernel, mem, kernel_module);
            continue;
        }
        if (!load_func_imports(import, segments, kernel, mem, snapshot) || !load_var_imports(import, segments, kernel, mem, kernel_module, snapshot))
            return false;
    }
    return true;
}

// Links each function stub of the module to the library the lookup finds for it, or unlinks it.
// The importers of the list are those of linked modules. The main module's imports are all weak.
static void link_imports(KernelState &kernel, MemState &mem, const KernelModule &module, bool link) {
    if (!module.info_segment_address)
        return;
    const sce_module_info_raw &info = module_info_of(mem, module);
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    const uint8_t *const base = module.info_segment_address.get(mem);
    const auto *const imports_end = reinterpret_cast<const sce_module_imports_raw *>(base + info.import_end);
    size_t snapshot_index = 0;
    for (const auto *imports = reinterpret_cast<const sce_module_imports_raw *>(base + info.import_top); imports < imports_end; imports = next_import(imports), ++snapshot_index) {
        ImportEntry import = read_import(mem, *imports);
        if (module.linkage_snapshot && snapshot_index < module.linkage_snapshot->imports.size())
            import = apply_import_snapshot(import, module.linkage_snapshot->imports[snapshot_index]);
        if (module.flags & SCE_KERNEL_MODULE_FLAG_MAIN)
            import.attr |= SCE_KERNEL_IMPORT_ATTR_WEAK_IMPORT;
        for (size_t i = 0; i < import.func_count; ++i) {
            const uint32_t nid = import.func_nids[i];
            const Address stub_address = import.func_entries[i].address();
            if (link) {
                const auto it = bindings.function_imports.emplace(nid, FuncBindingInfo{ stub_address, import.library_nid, import.library_name, import.version, import.attr, nullptr });
                link_stub(kernel, mem, nid, it->second);
                continue;
            }
            const auto range = bindings.function_imports.equal_range(nid);
            for (auto it = range.first; it != range.second; ++it) {
                if (it->second.entry_address == stub_address) {
                    bindings.function_imports.erase(it);
                    break;
                }
            }
            write_stub(Ptr<uint32_t>(stub_address).get(mem), nid, 0);
            invalidate_module_code(kernel, mem, stub_address, 3 * sizeof(uint32_t));
        }
    }
}

static bool is_entry_nid(uint32_t nid) {
    return nid == NID_MODULE_START || nid == NID_MODULE_STOP || nid == NID_MODULE_EXIT;
}

static bool is_parameter_nid(uint32_t nid) {
    return nid == NID_PROCESS_PARAM || nid == NID_MODULE_INFO || nid == NID_SYSLYB || nid == NID_MODULE_START_THREAD_PARAM || nid == NID_MODULE_STOP_THREAD_PARAM;
}

// Relocates the references of every module that imports a variable to a new address
static void relocate_var_imports(KernelState &kernel, MemState &mem, uint32_t nid, Address address) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    auto range = bindings.variable_imports.equal_range(nid);
    for (auto it = range.first; it != range.second; ++it) {
        const VarBindingInfo &var_binding_info = it->second;
        if (var_binding_info.size == 0)
            continue;

        SegmentInfosForReloc seg;
        for (int k = 0; k < MODULE_INFO_NUM_SEGMENTS; k++) {
            const auto &segment = var_binding_info.module->info.segments[k];
            if (segment.size > 0) {
                seg[k] = { segment.vaddr.address(), 0, segment.memsz }; // p_vaddr is not used in variable relocations
            }
        }

        // A variable's address can be written into instructions (MOVW/MOVT), which the JIT may already
        // have translated, so the translation of every word the relocation wrote is dropped, also when it
        // failed partway
        if (!seg.empty()) {
            std::vector<Address> patched;
            const void *relocation_data = var_binding_info.relocation_entries.data();
            if (var_binding_info.relocation_entries.empty())
                relocation_data = (var_binding_info.entry.cast<uint8_t>() + sizeof(VarImportsHeader)).get(mem);
            if (!relocate(relocation_data, var_binding_info.size, seg, mem, true, address, &patched))
                LOG_ERROR("Failed to relocate late binding info");
            for (const auto &segment : var_binding_info.module->info.segments) {
                if (segment.size && (segment.perms & 1) != 0)
                    invalidate_module_code(kernel, mem, segment.vaddr.address(), segment.memsz);
            }
            for (const Address word : patched)
                kernel.invalidate_jit_cache(word, sizeof(uint32_t));
        }
    }
}

// Writes a library's functions and variables to the export tables
static void publish_library(KernelState &kernel, MemState &mem, const sce_module_exports_raw &entry) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    if (kernel.debugger.log_exports)
        LOG_INFO("Loading exports from {}", entry.library_name ? Ptr<const char>(entry.library_name).get(mem) : "unknown");
    for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
        const uint32_t nid = nids[i];
        const Address address = entries[i].address();
        if (is_entry_nid(nid) || is_parameter_nid(nid))
            continue;
        if (kernel.debugger.log_exports)
            LOG_DEBUG("\tNID {} ({}) at {}", log_hex(nid), import_name(nid), log_hex(address));

        if (i < entry.num_syms_funcs) {
            // Only the library that actually took the plain NID entry may drop it again.
            if (bindings.exports.emplace(nid, address).second)
                bindings.export_owners.insert_or_assign(nid, entry.library_nid);
            bindings.library_exports.insert_or_assign(lib_export_key(entry.library_nid, nid), address);
            continue;
        }

        // The library that took a variable first keeps it, and the export replaces the stub word
        if (!bindings.export_owners.emplace(nid, entry.library_nid).second)
            continue;
        bindings.exports[nid] = address;
        relocate_var_imports(kernel, mem, nid, address);
        if (const auto it = bindings.variable_stubs.find(nid); it != bindings.variable_stubs.end()) {
            deallocate(mem, it->second);
            bindings.variable_stubs.erase(it);
        }
    }
}

// Takes a library's functions and variables out of the export tables, its variables become stub words
static void withdraw_library(KernelState &kernel, MemState &mem, const sce_module_exports_raw &entry) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
        const uint32_t nid = nids[i];
        if (is_entry_nid(nid) || is_parameter_nid(nid))
            continue;

        if (i < entry.num_syms_funcs) {
            // taiHEN may have moved the library key to a hook since, which stays
            if (const auto it = bindings.library_exports.find(lib_export_key(entry.library_nid, nid)); it != bindings.library_exports.end() && it->second == entries[i].address())
                bindings.library_exports.erase(it);
            // Redirects move the address but not the ownership, so only the owner may drop the plain entry.
            if (const auto it = bindings.export_owners.find(nid); it != bindings.export_owners.end() && it->second == entry.library_nid) {
                bindings.exports.erase(nid);
                bindings.export_owners.erase(it);
            }
            continue;
        }

        const auto owner = bindings.export_owners.find(nid);
        if (owner == bindings.export_owners.end() || owner->second != entry.library_nid)
            continue;
        bindings.export_owners.erase(owner);
        bindings.exports.erase(nid);
        relocate_var_imports(kernel, mem, nid, var_stub(kernel, mem, nid));
    }
}

// Links the unlinked stubs of a library's importers to it, those of a version up to the library's
static void link_unlinked_imports(KernelState &kernel, MemState &mem, const ExportLibrary &library) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    const sce_module_exports_raw &entry = entry_of(mem, library);
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    for (size_t i = 0; i < entry.num_syms_funcs; ++i) {
        const auto range = bindings.function_imports.equal_range(nids[i]);
        for (auto it = range.first; it != range.second; ++it) {
            FuncBindingInfo &import = it->second;
            uint32_t *const stub = Ptr<uint32_t>(import.entry_address).get(mem);
            if (import.library_nid != entry.library_nid || import.version > entry.version || !is_unlinked(stub) || !same_name(mem, import.library_name, entry.library_name))
                continue;
            import.library = &library;
            write_stub(stub, nids[i], entries[i].address());
            invalidate_module_code(kernel, mem, import.entry_address, 3 * sizeof(uint32_t));
        }
    }
}

// Adds a library to the list. A library of the same NID and name gets hidden by a NOLINK_EXPORT
// library if it is one too, or else by a library of a higher version.
static int register_library(KernelState &kernel, MemState &mem, ExportLibrary &library) {
    if (library.registered)
        return SCE_KERNEL_ERROR_MODULEMGR_OLD_LIB;
    const sce_module_exports_raw &entry = entry_of(mem, library);
    if ((entry.flags & SCE_KERNEL_EXPORT_ATTR_SYSLIB) || !(entry.flags & SCE_KERNEL_EXPORT_ATTR_AUTO_EXPORT))
        return 0;

    if (!kernel.is_primary_address_space(mem)) {
        ExportLibrary *const old_library = find_visible_library(kernel, mem, entry.library_nid, entry.library_name);
        if (old_library) {
            const sce_module_exports_raw &old = entry_of(mem, *old_library);
            const bool nolink = entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT;
            if (nolink != bool(old.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT) || (!nolink && entry.version <= old.version))
                return SCE_KERNEL_ERROR_MODULEMGR_OLD_LIB;
            withdraw_library(kernel, mem, old);
            library.older = old_library;
        }
        library.next = nullptr;
        library.registered = true;
        publish_library(kernel, mem, entry);
        link_unlinked_imports(kernel, mem, library);
        return 0;
    }

    ExportLibrary **link = &kernel.libraries;
    while (*link && !(entry_of(mem, **link).library_nid == entry.library_nid && same_name(mem, entry_of(mem, **link).library_name, entry.library_name)))
        link = &(*link)->next;
    if (*link) {
        const sce_module_exports_raw &old = entry_of(mem, **link);
        const bool nolink = entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT;
        if (nolink != bool(old.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT) || (!nolink && entry.version <= old.version))
            return SCE_KERNEL_ERROR_MODULEMGR_OLD_LIB;
        // The importers linked to the older library stay linked to it
        withdraw_library(kernel, mem, old);
        library.older = *link;
        *link = (*link)->next;
    }
    library.next = kernel.libraries;
    kernel.libraries = &library;
    library.registered = true;
    publish_library(kernel, mem, entry);
    link_unlinked_imports(kernel, mem, library);
    return 0;
}

// Takes a library out of the list, or out of the older libraries one of the list hides. Returns
// whether it was in the list itself.
static bool remove_library(KernelState &kernel, ExportLibrary &library) {
    for (ExportLibrary **link = &kernel.libraries; *link; link = &(*link)->next) {
        if (*link == &library) {
            if (library.older) {
                library.older->next = library.next;
                *link = library.older;
            } else
                *link = library.next;
            return true;
        }
        for (ExportLibrary **hidden = &(*link)->older; *hidden; hidden = &(*hidden)->older) {
            if (*hidden == &library) {
                *hidden = library.older;
                return false;
            }
        }
    }
    return false;
}

// Removes a library from the list, an older one it hid comes back. Each stub linked to it calls the
// HLE function until the lookup finds another library for it. A forced removal skips the check for
// strong imports.
static int unregister_library(KernelState &kernel, MemState &mem, ExportLibrary &library, bool forced) {
    const ModuleBindingView bindings = kernel.module_bindings(mem);
    const sce_module_exports_raw &entry = entry_of(mem, library);
    if (!library.registered)
        return (entry.flags & SCE_KERNEL_EXPORT_ATTR_SYSLIB) ? 0 : SCE_KERNEL_ERROR_LIBRARYDB_NO_LIB;
    // An import linked to the library counts even for a function the library doesn't export
    for (const auto &[nid, import] : bindings.function_imports) {
        if (!forced && import.library == &library && !(import.attr & SCE_KERNEL_IMPORT_ATTR_WEAK_IMPORT))
            return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
    }

    ExportLibrary *const older = library.older;
    if (kernel.is_primary_address_space(mem)) {
        if (remove_library(kernel, library)) {
            withdraw_library(kernel, mem, entry);
            if (older)
                publish_library(kernel, mem, entry_of(mem, *older));
        }
    } else if (find_visible_library(kernel, mem, entry.library_nid, entry.library_name) == &library) {
        withdraw_library(kernel, mem, entry);
        if (older && older->registered)
            publish_library(kernel, mem, entry_of(mem, *older));
    } else {
        for (const auto &[_, module] : kernel.loaded_modules) {
            if (!module || module->address_space != &mem)
                continue;
            for (ExportLibrary &candidate : module->libraries) {
                for (ExportLibrary **previous = &candidate.older; *previous; previous = &(*previous)->older) {
                    if (*previous == &library) {
                        *previous = library.older;
                        break;
                    }
                }
            }
        }
    }
    library.next = nullptr;
    library.older = nullptr;
    library.registered = false;

    for (auto &[nid, import] : bindings.function_imports) {
        if (import.library == &library)
            link_stub(kernel, mem, nid, import);
    }
    return 0;
}

int link_module(KernelState &kernel, MemState &mem, KernelModule &module) {
    const std::lock_guard<std::mutex> linker_lock(kernel.module_linker_mutex);
    if (module.address_space != &mem)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    link_imports(kernel, mem, module, true);
    for (ExportLibrary &library : module.libraries) {
        if (const int error = register_library(kernel, mem, library); error < 0) {
            link_imports(kernel, mem, module, false);
            return error;
        }
    }
    return 0;
}

int unlink_module(KernelState &kernel, MemState &mem, KernelModule &module, bool forced) {
    const std::lock_guard<std::mutex> linker_lock(kernel.module_linker_mutex);
    if (module.address_space != &mem)
        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    link_imports(kernel, mem, module, false);
    for (ExportLibrary &library : module.libraries) {
        if (const int error = unregister_library(kernel, mem, library, forced); error < 0) {
            if (!forced)
                link_imports(kernel, mem, module, true);
            return error;
        }
    }
    return 0;
}

ExportFunctions export_functions(const MemState &mem, const ExportLibrary &library) {
    const sce_module_exports_raw &entry = entry_of(mem, library);
    return { Ptr<const uint32_t>(entry.nid_table).get(mem), Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem), entry.num_syms_funcs };
}

uint32_t module_nid(const MemState &mem, const KernelModule &module) {
    return module_info_of(mem, module).module_nid;
}

Address find_module_export(const MemState &mem, const KernelModule &module, uint32_t nid) {
    if (module.linkage_snapshot) {
        for (const auto &record : module.linkage_snapshot->exports) {
            for (size_t i = 0; i < record.nids.size(); ++i) {
                if (record.nids[i] == nid && i < record.entries.size())
                    return record.entries[i].address();
            }
        }
    }
    for (const ExportLibrary &library : module.libraries) {
        const sce_module_exports_raw &entry = entry_of(mem, library);
        const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
        const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
        for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
            if (nids[i] == nid)
                return entries[i].address();
        }
    }
    return 0;
}

// Keeps a record of each export library, which the start registers, and reads the entry points and
// parameters from them
static void load_exports(KernelModule &kernel_module, const sce_module_info_raw &module, Ptr<const void> segment_address, KernelState &kernel, MemState &mem) {
    for (Address address = segment_address.address() + module.export_top; address < segment_address.address() + module.export_end; address += entry_of(mem, kernel_module.libraries.back()).size) {
        kernel_module.libraries.push_back({ address, nullptr, nullptr, false });
        const sce_module_exports_raw &entry = entry_of(mem, kernel_module.libraries.back());
        const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
        const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
        for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
            const uint32_t nid = nids[i];
            const Ptr<uint32_t> export_entry = entries[i];
            if (nid == NID_MODULE_START)
                kernel_module.info.start_entry = export_entry;
            else if (nid == NID_MODULE_STOP)
                kernel_module.info.stop_entry = export_entry;
            else if (nid == NID_MODULE_EXIT)
                kernel_module.info.exit_entry = export_entry;
            else if (nid == NID_MODULE_START_THREAD_PARAM)
                kernel_module.start_thread_param = export_entry.address();
            else if (nid == NID_MODULE_STOP_THREAD_PARAM)
                kernel_module.stop_thread_param = export_entry.address();
            else if (nid == NID_PROCESS_PARAM) {
                // The process parameters also add the libc parameter export
                const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
                if (!kernel.get_process_param(mem))
                    kernel.load_process_param(mem, export_entry);
            }
        }
    }
}

static bool copy_import_relocations(Address address, const MemState &mem, std::vector<uint32_t> &result) {
    if (!address)
        return true;
    VarImportsHeader header{};
    if (!copy_from_guest(mem, &header, address, sizeof(header)))
        return false;
    const uint32_t size = header.reloc_data_size > sizeof(header) ? header.reloc_data_size - sizeof(header) : 0;
    if (size % sizeof(uint32_t) != 0 || static_cast<uint64_t>(address) + sizeof(header) + size > (UINT64_C(1) << 32))
        return false;
    result.resize(size / sizeof(uint32_t));
    return !size || copy_from_guest(mem, result.data(), address + sizeof(header), size);
}

static std::optional<ModuleLinkageSnapshot> snapshot_module_linkage(const sce_module_info_raw &module, Ptr<const void> segment_address, const MemState &mem) {
    ModuleLinkageSnapshot result;
    const auto *base = segment_address.cast<const uint8_t>().get(mem);
    for (uint32_t offset = module.export_top; offset < module.export_end;) {
        const auto *raw = reinterpret_cast<const sce_module_exports_raw *>(base + offset);
        ModuleExportSnapshot record;
        record.library_nid = raw->library_nid;
        record.function_count = raw->num_syms_funcs;
        const size_t count = record.function_count + raw->num_syms_vars;
        if (count) {
            const auto *nids = Ptr<const uint32_t>(raw->nid_table).get(mem);
            const auto *entries = Ptr<const Ptr<uint32_t>>(raw->entry_table).get(mem);
            record.nids.assign(nids, nids + count);
            record.entries.assign(entries, entries + count);
        }
        result.exports.push_back(std::move(record));
        offset += raw->size;
    }
    for (uint32_t offset = module.import_top; offset < module.import_end;) {
        const auto *raw = reinterpret_cast<const sce_module_imports_raw *>(base + offset);
        ModuleImportSnapshot record;
        Address func_nids, func_entries, var_nids, var_entries;
        if (raw->size == 0x24) {
            const auto *short_raw = reinterpret_cast<const sce_module_imports_short_raw *>(raw);
            record.library_nid = short_raw->library_nid;
            func_nids = short_raw->func_nid_table;
            func_entries = short_raw->func_entry_table;
            var_nids = short_raw->var_nid_table;
            var_entries = short_raw->var_entry_table;
        } else {
            record.library_nid = raw->library_nid;
            func_nids = raw->func_nid_table;
            func_entries = raw->func_entry_table;
            var_nids = raw->var_nid_table;
            var_entries = raw->var_entry_table;
        }
        if (raw->num_syms_funcs) {
            const auto *nids = Ptr<const uint32_t>(func_nids).get(mem);
            const auto *entries = Ptr<const Ptr<uint32_t>>(func_entries).get(mem);
            record.function_nids.assign(nids, nids + raw->num_syms_funcs);
            record.function_entries.assign(entries, entries + raw->num_syms_funcs);
            for (const auto entry : record.function_entries) {
                std::array<uint32_t, 4> stub{};
                if (!copy_from_guest(mem, stub.data(), entry.address(), sizeof(stub)))
                    return std::nullopt;
                record.function_relocations.emplace_back();
                if (!copy_import_relocations(stub[3], mem, record.function_relocations.back()))
                    return std::nullopt;
            }
        }
        if (raw->num_syms_vars) {
            const auto *nids = Ptr<const uint32_t>(var_nids).get(mem);
            const auto *entries = Ptr<const Ptr<uint32_t>>(var_entries).get(mem);
            record.variable_nids.assign(nids, nids + raw->num_syms_vars);
            record.variable_entries.assign(entries, entries + raw->num_syms_vars);
            for (const auto entry : record.variable_entries) {
                record.variable_relocations.emplace_back();
                if (!copy_import_relocations(entry.address(), mem, record.variable_relocations.back()))
                    return std::nullopt;
            }
        }
        result.imports.push_back(std::move(record));
        offset += raw->size;
    }
    return result;
}

static bool imports_leave_segment_unchanged(const ModuleLinkageSnapshot &linkage, const SegmentInfosForReloc &segments, uint16_t segment_index, Address base, SceSize size) {
    const uint64_t end = uint64_t(base) + size;
    for (const ModuleImportSnapshot &import : linkage.imports) {
        const auto leaves_segment_unchanged = [&](const auto &tables) {
            for (const auto &relocations : tables) {
                uint16_t written_segments = 0;
                if (!validate_variable_relocations(relocations.data(), static_cast<uint32_t>(relocations.size() * sizeof(uint32_t)), segments, &written_segments)
                    || (written_segments & (uint16_t{ 1 } << segment_index)))
                    return false;
            }
            return true;
        };
        if (!leaves_segment_unchanged(import.function_relocations) || !leaves_segment_unchanged(import.variable_relocations))
            return false;
        for (const auto entry : import.function_entries) {
            const uint64_t stub = entry.address();
            if (stub < end && stub + 3 * sizeof(uint32_t) > base)
                return false;
        }
    }
    return true;
}

/**
 * \return Negative on failure
 */
static SceUID load_self_impl(KernelState &kernel, MemState &mem, const void *self, const std::string &self_path, const fs::path &dump_path, bool capture_shared_initial_segments, const std::shared_ptr<KernelModule> &initial_source, bool allow_process_tls, uint32_t module_load_flags, uint16_t flags, bool linker_lock_held = false) {
    std::unique_lock<std::mutex> linker_lock(kernel.module_linker_mutex, std::defer_lock);
    if (!linker_lock_held)
        linker_lock.lock();
    const uint8_t *const image_bytes = static_cast<const uint8_t *>(self);
    const SCE_header &self_header = *static_cast<const SCE_header *>(self);

    constexpr uint32_t SCE_MAGIC = 0x00454353; // "SCE\0"
    const bool is_self = (self_header.magic == SCE_MAGIC);

    if (is_self) {
        // assumes little endian host
        if (self_header.version != 3) {
            LOG_CRITICAL("SELF {} version {} is not supported.", self_path, self_header.version);
            return -1;
        }

        if (self_header.header_type != 1) {
            LOG_CRITICAL("SELF {} header type {} is not supported.", self_path, self_header.header_type);
            return -1;
        }

        if (self_path == "app0:sce_module/steroid.suprx") {
            LOG_CRITICAL("You're trying to load a vitamin dump. It is not supported.");
            return -1;
        }
    }

    const uint8_t *const elf_bytes = is_self ? (image_bytes + self_header.elf_offset) : image_bytes;
    const Elf32_Ehdr &elf = *reinterpret_cast<const Elf32_Ehdr *>(elf_bytes);
    const uint32_t module_info_offset = elf.e_entry & 0x3fffffff;
    const Elf32_Phdr *const segments = is_self
        ? reinterpret_cast<const Elf32_Phdr *>(image_bytes + self_header.phdr_offset)
        : reinterpret_cast<const Elf32_Phdr *>(elf_bytes + elf.e_phoff);
    const segment_info *const seg_infos = is_self
        ? reinterpret_cast<const segment_info *>(image_bytes + self_header.section_info_offset)
        : nullptr;

    // Verify ELF header is correct
    if (!EHDR_HAS_VALID_MAGIC(elf)) {
        LOG_CRITICAL("Cannot load file {}: invalid ELF magic.", self_path);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_CLASS] != ELFCLASS32) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected EI_CLASS {}.", self_path, elf.e_ident[EI_CLASS]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_DATA] != ELFDATA2LSB) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected EI_DATA {}.", self_path, elf.e_ident[EI_DATA]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_VERSION] != EV_CURRENT) {
        LOG_CRITICAL("Cannot load ELF {}: invalid EI_VERSION {}.", self_path, elf.e_ident[EI_VERSION]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_machine != EM_ARM) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected e_machine {}.", self_path, elf.e_machine);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    // log elf header
    LOG_TRACE("ELF Header: e_type: {}, e_machine: {}, e_version: {}, e_entry: {}, e_phoff: {}, e_shoff: {}, e_flags: {}, e_ehsize: {}, e_phentsize: {}, e_phnum: {}, e_shentsize: {}, e_shnum: {}, e_shstrndx: {}",
        log_hex(elf.e_type), log_hex(elf.e_machine), log_hex(elf.e_version), log_hex(elf.e_entry), log_hex(elf.e_phoff), log_hex(elf.e_shoff), log_hex(elf.e_flags), log_hex(elf.e_ehsize), log_hex(elf.e_phentsize), log_hex(elf.e_phnum), log_hex(elf.e_shentsize), log_hex(elf.e_shnum), log_hex(elf.e_shstrndx));

    bool isRelocatable;
    if (elf.e_type == ET_SCE_EXEC) {
        isRelocatable = false;
    } else if (elf.e_type == ET_SCE_RELEXEC) {
        isRelocatable = true;
    } else if (elf.e_type == ET_SCE_PSP2RELEXEC) {
        LOG_CRITICAL("Cannot load ELF {}: ET_SCE_PSP2RELEXEC is not supported.", self_path);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    } else {
        LOG_CRITICAL("Cannot load ELF {}: unexpected e_type {}.", self_path, elf.e_type);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    // TODO: is OSABI always 0?
    // TODO: is ABI_VERSION always 0?

    if (is_self) {
        LOG_DEBUG_IF(LOG_MODULE_LOADING, "Loading SELF at {}... (ELF type: {}, self_filesize: {}, self_offset: {}, module_info_offset: {})", self_path, log_hex(elf.e_type), log_hex(self_header.self_filesize), log_hex(self_header.self_offset), log_hex(module_info_offset));
    } else {
        LOG_DEBUG_IF(LOG_MODULE_LOADING, "Loading ELF at {}... (ELF type: {}, module_info_offset: {})", self_path, log_hex(elf.e_type), log_hex(module_info_offset));
    }

    auto get_seg_header_string = [](uint32_t p_type) {
        if (p_type == PT_NULL) {
            return "NULL";
        } else if (p_type == PT_LOAD) {
            return "LOAD";
        } else if (p_type == PT_SCE_COMMENT) {
            return "SCE Comment";
        } else if (p_type == PT_SCE_VERSION) {
            return "SCE Version";
        } else if ((PT_LOOS <= p_type) && (p_type <= PT_HIOS)) {
            return "OS-specific";
        } else if ((PT_LOPROC <= p_type) && (p_type <= PT_HIPROC)) {
            return "Processor-specific";
        } else {
            return "Unknown";
        }
    };

    SegmentInfosForReloc segment_reloc_info;
    ObjectStore *const store = kernel.get_process_object_store(mem);
    if (!store) {
        LOG_ERROR("Cannot load {} into an unavailable process", self_path);
        return SCE_KERNEL_ERROR_ERROR;
    }
    const auto sysmem_state = store->get_or_create<SysmemState>();
    SysmemState &sysmem = *sysmem_state;
    const SceKernelModulePtr kernelModuleInfo = std::make_shared<KernelModule>(mem);
    kernelModuleInfo->sysmem = sysmem_state;
    kernelModuleInfo->flags = flags;
    const bool shared_image = capture_shared_initial_segments || initial_source;
    const auto identity = shared_image ? kernel.get_process_identity(mem) : std::nullopt;
    if (shared_image && !identity) {
        LOG_ERROR("Cannot load shared module {} without a process identity", self_path);
        return SCE_KERNEL_ERROR_ERROR;
    }
    const bool primary_process = kernel.is_primary_address_space(mem);
    const bool game_process = shared_image && !primary_process && identity->budget_type == ProcessBudgetType::game;

    const auto free_all_segments = [&] {
        while (!kernelModuleInfo->shared_mappings.empty()) {
            const auto mapping = kernelModuleInfo->shared_mappings.back();
            if (!remove_external_mapping(mem, mapping.backing, mapping.size)) {
                LOG_ERROR("Cannot release shared segment at {} while loading {}", log_hex(mapping.address), self_path);
                return;
            }
            kernelModuleInfo->shared_mappings.pop_back();
        }
        for (size_t i = 0; i < MODULE_INFO_NUM_SEGMENTS; ++i) {
            auto &block = kernelModuleInfo->segment_blocks[i];
            if (block)
                free_block(mem, sysmem, std::exchange(block, nullptr));
            kernelModuleInfo->shared_address_reservations[i] = nullptr;
        }
    };

    for (Elf_Half seg_index = 0; seg_index < elf.e_phnum; ++seg_index) {
        const Elf32_Phdr &seg_header = segments[seg_index];
        // A SELF says where each segment is in the segment info, and the
        // program header's p_offset describes the ELF the SELF was made from
        // rather than the SELF itself. The two agree only when the whole ELF
        // was embedded at header_len, which is what fake SELFs used to do and
        // no real one does.
        const uint8_t *const seg_bytes = is_self
            ? (image_bytes + seg_infos[seg_index].offset)
            : (elf_bytes + seg_header.p_offset);

        const auto uncompress_segment = [&](void *dst) {
            unsigned long dest_bytes = seg_header.p_filesz;
            const uint8_t *const compressed_segment_bytes = image_bytes + seg_infos[seg_index].offset;
            int res = mz_uncompress(static_cast<unsigned char *>(dst), &dest_bytes, compressed_segment_bytes, static_cast<mz_ulong>(seg_infos[seg_index].length));
            assert(res == MZ_OK);
        };

        LOG_DEBUG_IF(LOG_MODULE_LOADING, "    [{}] (p_type: {}): p_offset: {}, p_vaddr: {}, p_paddr: {}, p_filesz: {}, p_memsz: {}, p_flags: {}, p_align: {}", get_seg_header_string(seg_header.p_type), log_hex(seg_header.p_type), log_hex(seg_header.p_offset), log_hex(seg_header.p_vaddr), log_hex(seg_header.p_paddr), log_hex(seg_header.p_filesz), log_hex(seg_header.p_memsz), log_hex(seg_header.p_flags), log_hex(seg_header.p_align));

        if (is_self && seg_infos[seg_index].encryption != 2) { // 0 should also be valid?
            LOG_ERROR("Cannot load ELF {}: invalid segment encryption status {}.", self_path, seg_infos[seg_index].encryption);
            free_all_segments();
            return -1;
        }

        if (seg_header.p_type == PT_NULL) {
            // Nothing to do.
        } else if (seg_header.p_type == PT_LOAD) {
            if (capture_shared_initial_segments && seg_header.p_memsz && seg_index >= MODULE_INFO_NUM_SEGMENTS) {
                LOG_ERROR("Cannot capture {}: loadable segment {} exceeds module information capacity", self_path, seg_index);
                free_all_segments();
                return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
            }
            if (seg_header.p_filesz > seg_header.p_memsz) {
                LOG_ERROR("Cannot load {}: segment {} has more file data than memory", self_path, seg_index);
                free_all_segments();
                return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
            }
            if (seg_header.p_memsz != 0) {
                if (seg_index >= MODULE_INFO_NUM_SEGMENTS) {
                    LOG_ERROR("Cannot load ELF {}: segment {} should not be loadable.", self_path, seg_index);
                    free_all_segments();
                    return -1;
                }

                // A segment is a memory block of its own that the app has no UID for, from the page of
                // its address to the end of the page of its last byte
                const bool is_text = (seg_header.p_flags & MODULE_SEGMENT_PERM_MASK) == MODULE_SEGMENT_PERM_TEXT;
                const SceKernelMemBlockType type = !shared_image
                    ? (is_text ? SCE_KERNEL_MEMBLOCK_TYPE_USER_RX : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW)
                    : !(seg_header.p_flags & 2)
                    ? (initial_source ? SCE_KERNEL_MEMBLOCK_TYPE_USER_SHARED_MAIN_RX : SCE_KERNEL_MEMBLOCK_TYPE_USER_SHARED_SHARED_RX)
                    : (game_process ? SCE_KERNEL_MEMBLOCK_TYPE_USER_SHARED_SHARED_RW : SCE_KERNEL_MEMBLOCK_TYPE_USER_SHARED_MAIN_RW);
                const MemBlockTypeInfo &info = *find_type_info(type);
                // A relocatable app's code block has a page with no memory below and above the code, and
                // goes anywhere
                const bool code_extras = is_text && (flags & SCE_KERNEL_MODULE_FLAG_MAIN) && isRelocatable && !(elf.e_flags & EF_SCE_NO_CODE_EXTRAS) && !kernel.no_code_extras;
                const SceSize extra_size = code_extras ? CODE_EXTRA_SIZE : 0;
                const Address page_offset = seg_header.p_vaddr % GUEST_PAGE_SIZE;
                const uint64_t block_end = align(static_cast<uint64_t>(seg_header.p_vaddr) + seg_header.p_memsz, GUEST_PAGE_SIZE);
                const Address block_base = seg_header.p_vaddr - page_offset;
                const uint64_t block_size_64 = block_end - block_base + 2 * extra_size;
                // A segment gets no block when it runs past the end of the address space, when its block is 4 GiB
                // or more, when it has more bytes in the file than in memory, or when a module with fixed addresses
                // asks for the first page
                const bool fits = block_end <= (UINT64_C(1) << 32) && block_size_64 < (UINT64_C(1) << 32) && seg_header.p_filesz <= seg_header.p_memsz && (block_base || isRelocatable);
                const SceSize block_size = fits ? static_cast<SceSize>(block_size_64) : 0;
                std::expected<MemBlockRef, SceInt32> block = std::unexpected(SCE_KERNEL_ERROR_NO_MEMORY);
                if (shared_image && !initial_source && !primary_process && block_size) {
                    std::vector<Block> skipped;
                    while (Block reservation = kernel.reserve_shared_module_address(block_size, isRelocatable ? 0 : block_base)) {
                        block = alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size,
                            { .attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE, .vbase = Ptr<void>(reservation.get()) });
                        if (block) {
                            kernelModuleInfo->shared_address_reservations[seg_index] = std::move(reservation);
                            break;
                        }
                        if (!isRelocatable || block.error() != SCE_KERNEL_ERROR_PARTITION_NO_VIRTUAL_ADDRESS)
                            break;
                        skipped.push_back(std::move(reservation));
                    }
                } else if (shared_image && !initial_source && isRelocatable) {
                    block = alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, {});
                } else {
                    block = code_extras
                        ? alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, { .attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_HIGH, .extraLow = extra_size, .extraHigh = extra_size })
                        : alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, { .attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE, .vbase = Ptr<void>(block_base) });
                }
                // A relocatable module goes anywhere when it can't have the address it asks for
                if (!block && isRelocatable && !code_extras && !shared_image)
                    block = alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, {});
                if (!block) {
                    LOG_CRITICAL("Loading {} ELF {} failed: Could not allocate {} bytes @ {} for segment {}.", (isRelocatable) ? "relocatable" : "fixed", self_path, log_hex(seg_header.p_memsz), log_hex(seg_header.p_vaddr), seg_index);
                    free_all_segments();
                    return SCE_KERNEL_ERROR_NO_MEMORY; // TODO is this correct?
                }
                const Address segment_address = (*block)->mapped_base() + page_offset;
                const SceSize mapped_size = (*block)->mapped_size();
                kernelModuleInfo->segment_blocks[seg_index] = std::move(*block);

                const Ptr<uint8_t> seg_ptr(segment_address);
                if (initial_source) {
                    const auto &initial_segment = initial_source->shared_initial_segments[seg_index];
                    const auto &backing = initial_source->shared_segment_backings[seg_index];
                    const auto &source_block = initial_source->segment_blocks[seg_index];
                    if (initial_segment.size() == seg_header.p_memsz) {
                        memcpy(seg_ptr.get(mem), initial_segment.data(), seg_header.p_memsz);
                    } else if (initial_source->shared_segments_copy_on_write[seg_index] && backing && source_block) {
                        const Address source_address = initial_source->info.segments[seg_index].vaddr.address();
                        const uint64_t offset = uint64_t(source_address) - source_block->mapped_base();
                        if (source_address < source_block->mapped_base() || offset > backing->size() || seg_header.p_memsz > backing->size() - offset) {
                            LOG_ERROR("Initial backing for module {} segment {} is invalid", self_path, seg_index);
                            free_all_segments();
                            return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
                        }
                        auto initial_view = backing->map(false);
                        if (!initial_view) {
                            free_all_segments();
                            return SCE_KERNEL_ERROR_NO_MEMORY;
                        }
                        memcpy(seg_ptr.get(mem), initial_view->data() + offset, seg_header.p_memsz);
                    } else {
                        LOG_ERROR("Initial image for module {} segment {} is missing or invalid", self_path, seg_index);
                        free_all_segments();
                        return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
                    }
                } else if (is_self && seg_infos[seg_index].compression == 2) {
                    uncompress_segment(seg_ptr.get(mem));
                } else {
                    memcpy(seg_ptr.get(mem), seg_bytes, seg_header.p_filesz);
                }
                // Fill only the bytes outside the initialized code segment.
                if (is_text) {
                    std::fill_n(seg_ptr.get(mem) - page_offset, page_offset, uint8_t{ 0xB6 });
                    const SceSize initialized_size = initial_source ? seg_header.p_memsz : seg_header.p_filesz;
                    std::fill_n(seg_ptr.get(mem) + initialized_size, mapped_size - page_offset - initialized_size, uint8_t{ 0xB6 });
                }

                segment_reloc_info[seg_index] = { segment_address, seg_header.p_vaddr, seg_header.p_memsz };
            }
        } else if (seg_header.p_type == PT_SCE_RELA) {
            const void *reloc_data = seg_bytes;
            std::unique_ptr<uint8_t[]> uncompressed;

            if (is_self && seg_infos[seg_index].compression == 2) {
                uncompressed = std::make_unique<uint8_t[]>(seg_header.p_filesz);
                uncompress_segment(uncompressed.get());
                reloc_data = uncompressed.get();
            }

            if (!relocate(reloc_data, seg_header.p_filesz, segment_reloc_info, mem)) {
                free_all_segments();
                return -1;
            }
        } else if ((seg_header.p_type == PT_SCE_COMMENT) || (seg_header.p_type == PT_SCE_VERSION)
            || (seg_header.p_type == PT_ARM_EXIDX) /* TODO: this may be important and require being loaded */) {
            LOG_INFO("{}: Skipping special segment {}...", self_path, log_hex(seg_header.p_type));
        } else {
            LOG_CRITICAL("{}: Skipping segment with unknown p_type {}!", self_path, log_hex(seg_header.p_type));
        }
    }

    const bool is_taihen_plugin = self_path.find(":tai/") != std::string::npos || self_path.find("/tai/") != std::string::npos;
    if (kernel.debugger.dump_elfs && !is_taihen_plugin) {
        const uint8_t *dump_begin = is_self ? (image_bytes + self_header.header_len) : elf_bytes;
        const uint8_t *dump_end;

        if (is_self) {
            dump_end = image_bytes + self_header.self_filesize;
        } else {
            size_t elf_size = 0;
            auto dump_segments = reinterpret_cast<const Elf32_Phdr *>(elf_bytes + elf.e_phoff);
            for (const auto &[seg_index, segment] : segment_reloc_info) {
                uint8_t *seg_bytes = Ptr<uint8_t>(segment.addr).get(mem);
                elf_size = std::max(elf_size, static_cast<size_t>(dump_segments[seg_index].p_offset) + static_cast<size_t>(dump_segments[seg_index].p_filesz));
            }
            dump_end = elf_bytes + elf_size;
        }

        std::vector<uint8_t> dump_elf(dump_begin, dump_end);
        if (is_self) {
            dump_elf.resize(self_header.elf_filesize);
        }

        Elf32_Phdr *dump_segments = reinterpret_cast<Elf32_Phdr *>(dump_elf.data() + elf.e_phoff);
        uint16_t last_index = 0;
        for (const auto &[seg_index, segment] : segment_reloc_info) {
            uint8_t *seg_bytes = Ptr<uint8_t>(segment.addr).get(mem);
            memcpy(dump_elf.data() + dump_segments[seg_index].p_offset, seg_bytes, dump_segments[seg_index].p_filesz);
            dump_segments[seg_index].p_vaddr = segment.addr;
            last_index = std::max(seg_index, last_index);
        }
        fs::create_directories(dump_path);
        const auto start = dump_segments[0].p_vaddr;
        const auto end = dump_segments[last_index].p_vaddr + dump_segments[last_index].p_filesz;
        const auto elf_name = fs::path(self_path).filename().stem().string();
        const auto filename = dump_path / fmt::format("{}-{}_{}.elf", log_hex_full(start), log_hex_full(end), elf_name);
        fs_utils::dump_data(filename, dump_elf.data(), dump_elf.size());
    }

    const unsigned int module_info_segment_index = elf.e_entry >> 30;
    const auto module_info_segment = segment_reloc_info.find(module_info_segment_index);
    if (module_info_segment == segment_reloc_info.end() || module_info_offset > module_info_segment->second.size
        || module_info_segment->second.size - module_info_offset < sizeof(sce_module_info_raw)) {
        LOG_ERROR("Invalid module information segment or offset in {}", self_path);
        free_all_segments();
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }
    const Ptr<const uint8_t> module_info_segment_address = Ptr<const uint8_t>(module_info_segment->second.addr);
    const uint8_t *const module_info_segment_bytes = module_info_segment_address.get(mem);
    const sce_module_info_raw module_info_copy = *reinterpret_cast<const sce_module_info_raw *>(module_info_segment_bytes + module_info_offset);
    const sce_module_info_raw *const module_info = &module_info_copy;
    if (!allow_process_tls && (module_info->tls_start || module_info->tls_filesz || module_info->tls_memsz)) {
        LOG_ERROR("Dynamic secondary module {} requires TLS, which is not yet isolated", self_path);
        free_all_segments();
        return SCE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }

    for (const auto &[seg, infos] : segment_reloc_info) {
        LOG_INFO("Loaded module segment {} @ [0x{:08X} - 0x{:08X} / 0x{:08X}] (size: 0x{:08X}) of module {}", seg, infos.addr, infos.addr + infos.size, infos.p_vaddr, infos.size, self_path);
    }

    kernelModuleInfo->info_segment_address = module_info_segment_address;
    kernelModuleInfo->info_offset = module_info_offset;
    kernelModuleInfo->module_nid = module_info->module_nid;
    kernelModuleInfo->module_flags = (module_load_flags & 0x8000) != 0 ? 0x1000 : 0;
    kernelModuleInfo->shared_module_original = capture_shared_initial_segments
        && identity->budget_type == ProcessBudgetType::system;
    if (!kernel.is_primary_address_space(mem) && (module_info->export_top != module_info->export_end || module_info->import_top != module_info->import_end)) {
        kernelModuleInfo->linkage_snapshot = snapshot_module_linkage(*module_info, module_info_segment_address, mem);
        if (!kernelModuleInfo->linkage_snapshot) {
            LOG_ERROR("Invalid import relocation table in {}", self_path);
            free_all_segments();
            return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
        }
    }
    kernelModuleInfo->set_state(ModuleState::loaded);
    // The app info starts with the program authority ID
    if (is_self)
        memcpy(&kernelModuleInfo->auth_id, image_bytes + self_header.appinfo_offset, sizeof(kernelModuleInfo->auth_id));

    auto *sceKernelModuleInfo = &kernelModuleInfo->info;
    sceKernelModuleInfo->size = sizeof(*sceKernelModuleInfo);
    strncpy(sceKernelModuleInfo->module_name, module_info->name, 28);
    // unk28
    if (module_info->module_start != 0xffffffff && module_info->module_start != 0)
        sceKernelModuleInfo->start_entry = module_info_segment_address + module_info->module_start;
    // unk30
    if (module_info->module_stop != 0xffffffff && module_info->module_stop != 0)
        sceKernelModuleInfo->stop_entry = module_info_segment_address + module_info->module_stop;

    const auto seg_ptr = [&](uint32_t offset) { return Ptr<const void>(offset ? module_info_segment_address.address() + offset : 0); };
    sceKernelModuleInfo->exidx_top = seg_ptr(module_info->exidx_top);
    sceKernelModuleInfo->exidx_btm = seg_ptr(module_info->exidx_end);
    sceKernelModuleInfo->extab_top = seg_ptr(module_info->extab_top);
    sceKernelModuleInfo->extab_btm = seg_ptr(module_info->extab_end);

    sceKernelModuleInfo->tlsInit = Ptr<const void>(!module_info->tls_start ? 0 : (module_info_segment_address.address() + module_info->tls_start));
    sceKernelModuleInfo->tlsInitSize = module_info->tls_filesz;
    sceKernelModuleInfo->tlsAreaSize = module_info->tls_memsz;
    if (sceKernelModuleInfo->tlsInit) {
        kernel.set_thread_tls_info(mem, { sceKernelModuleInfo->tlsInit, sceKernelModuleInfo->tlsInitSize, sceKernelModuleInfo->tlsAreaSize });
    }

    strncpy(sceKernelModuleInfo->path, self_path.c_str(), 255);

    for (Elf_Half segment_index = 0; segment_index < elf.e_phnum; ++segment_index) {
        // Skip non-loadable segments
        auto it = segment_reloc_info.find(segment_index);
        if (it == segment_reloc_info.end())
            continue;

        SceKernelSegmentInfo &segment = sceKernelModuleInfo->segments[segment_index];
        segment.size = sizeof(segment);
        segment.perms = segments[segment_index].p_flags & MODULE_SEGMENT_PERM_MASK;
        segment.vaddr = it->second.addr;
        segment.memsz = segments[segment_index].p_memsz;
        segment.filesz = segments[segment_index].p_filesz;
        if (capture_shared_initial_segments && segment.memsz) {
            const auto *data = Ptr<const uint8_t>(segment.vaddr.address()).get(mem);
            kernelModuleInfo->shared_initial_segments[segment_index].assign(data, data + segment.memsz);
        }
    }

    std::optional<ModuleLinkageSnapshot> original_linkage;
    const ModuleLinkageSnapshot *shared_linkage = nullptr;
    if (mem.use_page_table && kernelModuleInfo->shared_module_original && module_info->import_top != module_info->import_end) {
        if (kernelModuleInfo->linkage_snapshot) {
            shared_linkage = &*kernelModuleInfo->linkage_snapshot;
        } else {
            original_linkage = snapshot_module_linkage(*module_info, module_info_segment_address, mem);
            if (original_linkage)
                shared_linkage = &*original_linkage;
            else
                LOG_WARN("Cannot inspect imports of shared module {}; keeping its segments private", self_path);
        }
    }
    if (mem.use_page_table && (initial_source || kernelModuleInfo->shared_module_original)) {
        for (size_t i = 0; i < MODULE_INFO_NUM_SEGMENTS; ++i) {
            const auto &segment = sceKernelModuleInfo->segments[i];
            const auto &block = kernelModuleInfo->segment_blocks[i];
            if (!segment.size || !block || (segment.perms & 2))
                continue;
            const Address base = block->mapped_base();
            const SceSize size = block->mapped_size();
            if (base % mem.host_page_size || size % mem.host_page_size)
                continue;
            if (!initial_source && module_info->import_top != module_info->import_end && !shared_linkage)
                continue;

            std::shared_ptr<SharedMemory> backing;
            bool copy_on_write = false;
            if (initial_source) {
                backing = initial_source->shared_segment_backings[i];
                if (!backing)
                    continue;
                copy_on_write = initial_source->shared_segments_copy_on_write[i];
                if (backing->size() != size) {
                    LOG_ERROR("Shared backing size mismatch for {} segment {}", self_path, i);
                    free_all_segments();
                    return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
                }
            } else {
                copy_on_write = shared_linkage && !imports_leave_segment_unchanged(*shared_linkage, segment_reloc_info, static_cast<uint16_t>(i), base, size);
                backing = SharedMemory::create(size);
                if (!backing) {
                    free_all_segments();
                    return SCE_KERNEL_ERROR_NO_MEMORY;
                }
                if (copy_on_write) {
                    auto initializer = backing->map(true);
                    if (!initializer) {
                        free_all_segments();
                        return SCE_KERNEL_ERROR_NO_MEMORY;
                    }
                    std::memcpy(initializer->data(), Ptr<const uint8_t>(base).get(mem), size);
                }
            }
            std::shared_ptr<SharedMemoryView> view(backing->map(true, copy_on_write));
            if (!view) {
                free_all_segments();
                return SCE_KERNEL_ERROR_NO_MEMORY;
            }
            if (!initial_source && !copy_on_write)
                std::memcpy(view->data(), Ptr<const uint8_t>(base).get(mem), size);
            if (!map_external_memory(mem, base, size, view->data(), view, true, true, copy_on_write)) {
                LOG_ERROR("Cannot map shared backing for {} segment {}", self_path, i);
                free_all_segments();
                return SCE_KERNEL_ERROR_ERROR;
            }
            kernelModuleInfo->shared_mappings.push_back({ view->data(), base, size });
            kernelModuleInfo->shared_segment_backings[i] = std::move(backing);
            kernelModuleInfo->shared_segments_copy_on_write[i] = copy_on_write;
            if (!initial_source && copy_on_write)
                std::vector<uint8_t>().swap(kernelModuleInfo->shared_initial_segments[i]);
        }
    }

    if (original_linkage && !kernelModuleInfo->shared_mappings.empty())
        kernelModuleInfo->linkage_snapshot = std::move(original_linkage);

    LOG_INFO("Linking {} {}...", is_self ? "SELF" : "ELF", self_path);
    if (self_path.contains("eboot.bin"))
        LOG_INFO("eboot.bin module NID: {}", log_hex(module_info->module_nid));

    load_exports(*kernelModuleInfo, *module_info, module_info_segment_address, kernel, mem);

    if (!load_imports(*kernelModuleInfo, *module_info, module_info_segment_address, segment_reloc_info, kernel, mem)) {
        load_imports(*kernelModuleInfo, *module_info, module_info_segment_address, segment_reloc_info, kernel, mem, true);
        const auto process_param = kernel.get_process_param(mem);
        if (process_param) {
            for (const auto &[_, segment] : segment_reloc_info) {
                if (process_param.address() >= segment.addr && process_param.address() - segment.addr <= segment.size
                    && sizeof(SceProcessParam) <= segment.size - (process_param.address() - segment.addr)) {
                    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
                    kernel.unload_process_param(mem, process_param.cast<uint32_t>());
                    break;
                }
            }
        }
        free_all_segments();
        return -1;
    }
    if (sceKernelModuleInfo->tlsInit)
        kernel.set_thread_tls_info(mem, { sceKernelModuleInfo->tlsInit, sceKernelModuleInfo->tlsInitSize, sceKernelModuleInfo->tlsAreaSize });
    if (initial_source) {
        if (kernelModuleInfo->shared_mappings.empty())
            LOG_WARN_ONCE("Shared module segments remain private until backing lifetime and code writes are coordinated (first: {})", self_path);
        else {
            const size_t copy_on_write_count = std::count(kernelModuleInfo->shared_segments_copy_on_write.begin(), kernelModuleInfo->shared_segments_copy_on_write.end(), true);
            LOG_INFO("Mapped {} read-only segment(s) of {} with original module {} ({} copy-on-write)", kernelModuleInfo->shared_mappings.size(), self_path, initial_source->info.modid, copy_on_write_count);
        }
        kernelModuleInfo->shared_mapping_source = initial_source;
        ++initial_source->shared_mapping_references;
    }
    const SceUID uid = kernel.get_next_uid();
    sceKernelModuleInfo->modid = uid;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        kernel.loaded_modules[uid] = kernelModuleInfo;
    }
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        kernel.module_uid_by_nid[&mem][module_info->module_nid] = uid;
        kernel.module_uid_layers[&mem][module_info->module_nid].push_back(uid);
    }

    return uid;
}

SceUID load_self(KernelState &kernel, MemState &mem, const void *self, const std::string &self_path, const fs::path &dump_path, bool capture_shared_initial_segments, bool allow_process_tls, uint32_t module_load_flags, uint16_t flags) {
    return load_self_impl(kernel, mem, self, self_path, dump_path, capture_shared_initial_segments, nullptr, allow_process_tls, module_load_flags, flags);
}

SceUID load_self(KernelState &kernel, MemState &mem, const void *self, const std::string &self_path, const fs::path &dump_path, uint16_t flags) {
    const SceUID uid = load_self_impl(kernel, mem, self, self_path, dump_path, false, nullptr, true, 0, flags);
    if (uid > 0) {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        if (const auto it = kernel.loaded_modules.find(uid); it != kernel.loaded_modules.end())
            it->second->flags = flags;
    }
    return uid;
}

std::optional<SceUID> load_shared_self(KernelState &kernel, MemState &mem, const std::string &path, bool allow_process_tls, uint32_t module_load_flags) {
    std::unique_lock<std::mutex> linker_lock(kernel.module_linker_mutex);
    std::shared_ptr<KernelModule> source;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        for (auto it = kernel.loaded_modules.rbegin(); it != kernel.loaded_modules.rend(); ++it) {
            const auto &module = it->second;
            if (module->address_space != &mem && module->shared_module_original && path == module->info.path) {
                source = module;
                break;
            }
        }
    }
    if (!source)
        return std::nullopt;
    LOG_INFO("Loading shared module {} from process image {}", path, source->info.modid);

    struct InitialImageHeader {
        Elf32_Ehdr elf{};
        std::array<Elf32_Phdr, MODULE_INFO_NUM_SEGMENTS> segments{};
    } image;
    image.elf.e_ident[EI_MAG0] = ELFMAG0;
    image.elf.e_ident[EI_MAG1] = ELFMAG1;
    image.elf.e_ident[EI_MAG2] = ELFMAG2;
    image.elf.e_ident[EI_MAG3] = ELFMAG3;
    image.elf.e_ident[EI_CLASS] = ELFCLASS32;
    image.elf.e_ident[EI_DATA] = ELFDATA2LSB;
    image.elf.e_ident[EI_VERSION] = EV_CURRENT;
    image.elf.e_type = ET_SCE_EXEC;
    image.elf.e_machine = EM_ARM;
    image.elf.e_phoff = offsetof(InitialImageHeader, segments);
    image.elf.e_phnum = MODULE_INFO_NUM_SEGMENTS;
    bool found_module_info = false;
    for (size_t i = 0; i < MODULE_INFO_NUM_SEGMENTS; ++i) {
        const auto &segment = source->info.segments[i];
        if (!segment.size)
            continue;
        const bool has_backing_image = source->shared_segments_copy_on_write[i] && source->shared_segment_backings[i] && source->segment_blocks[i];
        if (!segment.memsz || (source->shared_initial_segments[i].size() != segment.memsz && !has_backing_image) || segment.filesz > segment.memsz) {
            LOG_ERROR("Initial image for module {} segment {} is missing or invalid", source->info.module_name, i);
            return SCE_KERNEL_ERROR_INVALID_ARGUMENT;
        }
        auto &header = image.segments[i];
        header.p_type = PT_LOAD;
        header.p_vaddr = segment.vaddr.address();
        header.p_filesz = segment.filesz;
        header.p_memsz = segment.memsz;
        header.p_flags = segment.perms;
        if (source->info_segment_address.address() == segment.vaddr.address()) {
            if (source->info_offset > 0x3fffffff) {
                LOG_ERROR("Invalid module information offset for {}", source->info.module_name);
                return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
            }
            image.elf.e_entry = (static_cast<uint32_t>(i) << 30) | source->info_offset;
            found_module_info = true;
        }
    }
    if (!found_module_info) {
        LOG_ERROR("Initial image for module {} has no module information segment", source->info.module_name);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }
    const SceUID result = load_self_impl(kernel, mem, &image, source->info.path, {}, false, source, allow_process_tls, module_load_flags, 0, true);
    if (result < 0 && result != SCE_KERNEL_ERROR_NO_MEMORY)
        LOG_ERROR("Failed to instantiate shared module {} from {}", path, source->info.modid);
    return result;
}

static int unload_self_locked(KernelState &kernel, MemState &mem, KernelModule &module) {
    if (module.address_space != &mem) {
        LOG_ERROR("Cannot unload module {} from a different address space", module.info.modid);
        return -1;
    }
    if (module.startup_references.load() != 0)
        return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
    if (module.shared_mapping_references != 0)
        return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
    if (!module.info_segment_address) {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        kernel.loaded_modules.erase(module.info.modid);
        return 0;
    }
    while (!module.shared_mappings.empty()) {
        const auto mapping = module.shared_mappings.back();
        if (!remove_external_mapping(mem, mapping.backing, mapping.size)) {
            LOG_ERROR("Cannot unload module {} while a shared segment is overlaid", module.info.modid);
            return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
        }
        invalidate_module_code(kernel, mem, mapping.address, mapping.size);
        module.shared_mappings.pop_back();
    }
    LOG_INFO("Unlinking self...");
    const sce_module_info_raw *const module_info = reinterpret_cast<const sce_module_info_raw *>(module.info_segment_address.get(mem) + module.info_offset);
    // A start or stop that failed in the middle of the libraries leaves the module partly linked,
    // which goes with it so that nothing points into freed memory
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        link_imports(kernel, mem, module, false);
        for (ExportLibrary &library : module.libraries) {
            if (library.registered)
                unregister_library(kernel, mem, library, true);
        }
    }

    SegmentInfosForReloc segment_reloc_info;
    for (int i = 0; i < MODULE_INFO_NUM_SEGMENTS; i++) {
        const auto &segment = module.info.segments[i];
        if (segment.size == 0)
            continue;

        segment_reloc_info[i] = { segment.vaddr.address(), 0, segment.memsz }; // p_vaddr is not used in variable relocations
    }

    if (!load_imports(module, *module_info, module.info_segment_address, segment_reloc_info, kernel, mem, true)) {
        return -1;
    }

    if (module.shared_mapping_source) {
        if (module.shared_mapping_source->shared_mapping_references != 0)
            --module.shared_mapping_source->shared_mapping_references;
        module.shared_mapping_source.reset();
    }

    const uint32_t mod_nid = module.module_nid;

    const auto process_param = kernel.get_process_param(mem);
    if (process_param) {
        for (const auto &[_, segment] : segment_reloc_info) {
            if (process_param.address() >= segment.addr && process_param.address() - segment.addr <= segment.size
                && sizeof(SceProcessParam) <= segment.size - (process_param.address() - segment.addr)) {
                const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
                kernel.unload_process_param(mem, process_param.cast<uint32_t>());
                break;
            }
        }
    }

    // last step: free the memory
    if (module.info.tlsInit && kernel.get_thread_tls_info(mem).address == module.info.tlsInit) {
        ThreadTlsInfo replacement{};
        SceUID replacement_id = 0;
        {
            const std::lock_guard<std::mutex> lock(kernel.mutex);
            for (const auto &[candidate_id, candidate] : kernel.loaded_modules) {
                if (candidate_id == module.info.modid || candidate->address_space != &mem || !candidate->info.tlsInit || candidate_id <= replacement_id)
                    continue;
                replacement_id = candidate_id;
                replacement = { candidate->info.tlsInit, candidate->info.tlsInitSize, candidate->info.tlsAreaSize };
            }
        }
        if (replacement.address) {
            kernel.set_thread_tls_info(mem, replacement);
            LOG_INFO("Restored thread TLS template from module {} after unloading module {}", replacement_id, module.info.modid);
        } else {
            kernel.clear_thread_tls_info(mem);
            LOG_INFO("Cleared thread TLS template from unloading module {}", module.info.modid);
        }
    }

    SysmemState &sysmem = *module.sysmem;
    for (int i = 0; i < MODULE_INFO_NUM_SEGMENTS; i++) {
        const auto &segment = module.info.segments[i];
        if (segment.size == 0)
            continue;

        invalidate_module_code(kernel, mem, segment.vaddr.address(), segment.memsz);
        free_block(mem, sysmem, std::exchange(module.segment_blocks[i], nullptr));
        module.shared_address_reservations[i] = nullptr;
    }

    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        kernel.loaded_modules.erase(module.info.modid);
    }
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        // Another copy of the file may have the NID now
        const auto process = kernel.module_uid_by_nid.find(&mem);
        const auto process_layers = kernel.module_uid_layers.find(&mem);
        if (process != kernel.module_uid_by_nid.end() && process_layers != kernel.module_uid_layers.end()) {
            const auto layer = process_layers->second.find(mod_nid);
            if (layer != process_layers->second.end()) {
                auto &uids = layer->second;
                const auto uid = std::find(uids.begin(), uids.end(), static_cast<uint32_t>(module.info.modid));
                if (uid != uids.end()) {
                    uids.erase(uid);
                    if (uids.empty()) {
                        process_layers->second.erase(layer);
                        process->second.erase(mod_nid);
                    } else {
                        process->second[mod_nid] = uids.back();
                    }
                }
            }
        }
    }

    return 0;
}

int unload_self(KernelState &kernel, MemState &mem, KernelModule &module) {
    const std::lock_guard<std::mutex> linker_lock(kernel.module_linker_mutex);
    return unload_self_locked(kernel, mem, module);
}

int unload_process_modules(KernelState &kernel, MemState &mem) {
    const std::lock_guard<std::mutex> linker_lock(kernel.module_linker_mutex);
    std::vector<SceKernelModulePtr> modules;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        for (auto it = kernel.loaded_modules.rbegin(); it != kernel.loaded_modules.rend(); ++it) {
            const auto &module = it->second;
            if (module->address_space != &mem)
                continue;
            if (module->startup_references.load() != 0 || module->shared_mapping_references != 0) {
                LOG_ERROR("Cannot tear down process: module {} ({}) is still in use", module->info.modid, module->info.module_name);
                return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
            }
            modules.push_back(module);
        }
    }
    for (const auto &module : modules) {
        if (const int error = unload_self_locked(kernel, mem, *module); error < 0) {
            LOG_ERROR("Cannot unload process module {} ({}): {}", module->info.modid, module->info.module_name, log_hex(error));
            return error;
        }
    }
    return 0;
}

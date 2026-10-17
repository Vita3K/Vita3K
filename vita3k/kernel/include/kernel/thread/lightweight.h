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

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <cstdint>
#include <span>
#include <string>

namespace threadmgr {

bool copy_sync_guest_bytes(MemState &mem, Address address, void *data, uint32_t size, bool write);

template <typename T>
inline Ref<T> find_process_sync_object(KernelState &kernel, const ThreadState &caller, SceUID uid) {
    const Ref<T> object = kernel.objects.find<T>(uid);
    if (!object)
        return {};
    const MemState &mem = caller.cpu->mem;
    const bool accessible = object->address_space ? object->address_space == &mem : kernel.is_primary_address_space(mem);
    return accessible || (object->attr & SCE_KERNEL_ATTR_OPENABLE) ? object : Ref<T>{};
}

SemaphoreRef find_semaphore(KernelState &kernel, const ThreadState &caller, SceUID uid);
MutexRef find_heavy_mutex(KernelState &kernel, const ThreadState &caller, SceUID uid);
bool copy_lw_mutex_name(MemState &mem, Ptr<const char> name, std::string &out);
Ref<LwMutex> find_lw_mutex(KernelState &kernel, const ThreadState &caller, Ptr<SceKernelLwMutexWork> workarea);
Ref<LwCond> find_lw_cond(KernelState &kernel, const ThreadState &caller, Ptr<SceKernelLwCondWork> workarea);

} // namespace threadmgr

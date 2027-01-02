// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <kernel/thread/lightweight.h>

namespace threadmgr {

bool copy_sync_guest_bytes(MemState &mem, Address address, void *data, uint32_t size, bool write) {
    if (!size)
        return true;
    const GuestMemoryRange range{ address, size };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!pin)
        return false;
    auto *bytes = static_cast<uint8_t *>(data);
    for (uint32_t i = 0; i < size; ++i) {
        auto *guest = Ptr<uint8_t>(address + i).get(mem);
        if (write)
            *guest = bytes[i];
        else
            bytes[i] = *guest;
    }
    unpin_guest_memory(mem, pin);
    return true;
}

SemaphoreRef find_semaphore(KernelState &kernel, const ThreadState &caller, SceUID uid) {
    return find_process_sync_object<Semaphore>(kernel, caller, uid);
}

MutexRef find_heavy_mutex(KernelState &kernel, const ThreadState &caller, SceUID uid) {
    const Ref<HeavyMutex> mutex = kernel.objects.find<HeavyMutex>(uid);
    if (!mutex)
        return {};
    const MemState &mem = caller.cpu->mem;
    const bool accessible = mutex->address_space ? mutex->address_space == &mem : kernel.is_primary_address_space(mem);
    return accessible || (mutex->attr & SCE_KERNEL_ATTR_OPENABLE) ? mutex : MutexRef{};
}

bool copy_lw_mutex_name(MemState &mem, Ptr<const char> name, std::string &out) {
    if (!name)
        return false;
    for (uint32_t i = 0; i < 4096; ++i) {
        const uint64_t address = uint64_t(name.address()) + i;
        if (address > UINT32_MAX)
            return false;
        const GuestMemoryRange range{ static_cast<Address>(address), 1 };
        const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
        if (!pin)
            return false;
        const char ch = *Ptr<const char>(range.address).get(mem);
        unpin_guest_memory(mem, pin);
        if (!ch)
            return true;
        out.push_back(ch);
    }
    return false;
}

Ref<LwMutex> find_lw_mutex(KernelState &kernel, const ThreadState &caller, Ptr<SceKernelLwMutexWork> workarea) {
    if (!workarea || !is_valid_addr_len(caller.cpu->mem, workarea.address(), sizeof(SceKernelLwMutexWork)))
        return {};
    const Ref<LwMutex> mutex = kernel.objects.find<LwMutex>(workarea.get(caller.cpu->mem)->uid);
    return mutex && mutex->address_space == &caller.cpu->mem && mutex->workarea.address() == workarea.address() ? mutex : Ref<LwMutex>{};
}

Ref<LwCond> find_lw_cond(KernelState &kernel, const ThreadState &caller, Ptr<SceKernelLwCondWork> workarea) {
    if (!workarea || !is_valid_addr_len(caller.cpu->mem, workarea.address(), sizeof(SceKernelLwCondWork)))
        return {};
    const Ref<LwCond> condition = kernel.objects.find<LwCond>(workarea.get(caller.cpu->mem)->uid);
    return condition && condition->address_space == &caller.cpu->mem && condition->workarea.address() == workarea.address() ? condition : Ref<LwCond>{};
}

} // namespace threadmgr

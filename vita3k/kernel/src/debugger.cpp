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

#include "agent_expression.h"

#include <kernel/debugger.h>
#include <kernel/state.h>

#include <cpu/state.h>

#include <algorithm>
#include <cstring>
#include <optional>

void Debugger::add_breakpoint(MemState &mem, uint32_t addr, bool thumb_mode, std::vector<BreakpointCondition> conditions) {
    const auto lock = std::lock_guard(mutex);
    // GDB sends a breakpoint again when its conditions change
    if (const auto it = breakpoints.find(addr); it != breakpoints.end()) {
        it->second.conditions = std::move(conditions);
        return;
    }
    Breakpoint bk;
    bk.thumb_mode = thumb_mode;
    bk.conditions = std::move(conditions);
    if (thumb_mode) {
        std::memcpy(&bk.data, Ptr<uint8_t>(addr).get(mem), sizeof(arm::THUMB_BKPT));
        std::memcpy(Ptr<uint8_t>(addr).get(mem), &arm::THUMB_BKPT, sizeof(arm::THUMB_BKPT));
    } else {
        std::memcpy(&bk.data, Ptr<uint8_t>(addr).get(mem), sizeof(arm::ARM_BKPT));
        std::memcpy(Ptr<uint8_t>(addr).get(mem), &arm::ARM_BKPT, sizeof(arm::ARM_BKPT));
    }
    breakpoints.emplace(addr, bk);
    parent.invalidate_jit_cache(addr, arm::ARM_INSTRUCTION_SIZE);
}

void Debugger::remove_breakpoint(MemState &mem, uint32_t addr) {
    const auto lock = std::lock_guard(mutex);
    if (breakpoints.contains(addr)) {
        auto last = breakpoints[addr];
        std::memcpy(Ptr<uint8_t>(addr).get(mem), &last.data, last.thumb_mode ? sizeof(arm::THUMB_BKPT) : sizeof(arm::ARM_BKPT));
        breakpoints.erase(addr);
        parent.invalidate_jit_cache(addr, arm::ARM_INSTRUCTION_SIZE);
    }
}

Debugger::Debugger(KernelState &kernel)
    : parent(kernel) {
}

void Debugger::remove_all_breakpoints(MemState &mem) {
    const auto lock = std::lock_guard(mutex);
    for (const auto &[addr, bk] : breakpoints) {
        std::memcpy(Ptr<uint8_t>(addr).get(mem), &bk.data, bk.thumb_mode ? sizeof(arm::THUMB_BKPT) : sizeof(arm::ARM_BKPT));
        parent.invalidate_jit_cache(addr, arm::ARM_INSTRUCTION_SIZE);
    }
    breakpoints.clear();
}

void Debugger::notify_breakpoint(SceUID thread_id) {
    {
        std::lock_guard<std::mutex> lock(break_mutex);
        break_thread_id = thread_id;
        has_break = true;
    }
    break_cv.notify_one();
}

void Debugger::add_watch_memory_addr(Address addr, size_t size, WatchType type) {
    const auto lock = std::lock_guard(watch_mutex);
    watchpoints.push_back({ addr, size, type });
}

void Debugger::remove_watch_memory_addr(Address addr, size_t size, WatchType type) {
    const auto lock = std::lock_guard(watch_mutex);
    const auto it = std::find_if(watchpoints.begin(), watchpoints.end(), [&](const WatchMemory &watch) {
        return watch.start == addr && watch.size == size && watch.type == type;
    });
    if (it != watchpoints.end())
        watchpoints.erase(it);
}

void Debugger::remove_all_watchpoints() {
    const auto lock = std::lock_guard(watch_mutex);
    watchpoints.clear();
    watch_hits.clear();
}

// TODO use boost icl or interval tree instead if this turns out to be a significant bottleneck
bool Debugger::check_watchpoint(SceUID thread_id, Address addr, size_t size, bool is_write) {
    const auto lock = std::lock_guard(watch_mutex);
    for (const WatchMemory &watch : watchpoints) {
        // Any byte of the access in the watched range
        if (addr >= watch.start + watch.size || watch.start >= addr + size)
            continue;
        if (watch.type == WatchType::ACCESS
            || (watch.type == WatchType::WRITE && is_write)
            || (watch.type == WatchType::READ && !is_write)) {
            watch_hits[thread_id] = watch;
            return true;
        }
    }
    return false;
}

std::optional<WatchMemory> Debugger::take_watch_hit(SceUID thread_id) {
    const auto lock = std::lock_guard(watch_mutex);
    const auto it = watch_hits.find(thread_id);
    if (it == watch_hits.end())
        return std::nullopt;
    const WatchMemory hit = it->second;
    watch_hits.erase(it);
    return hit;
}

void Debugger::clear_watch_hits() {
    const auto lock = std::lock_guard(watch_mutex);
    watch_hits.clear();
}

bool Debugger::memory_watched() {
    const auto lock = std::lock_guard(watch_mutex);
    return watch_memory || !watchpoints.empty();
}

bool Debugger::breakpoint_stops(MemState &mem, CPUState &cpu) {
    const auto lock = std::lock_guard(mutex);
    const auto it = breakpoints.find(cpu.get_pc() & ~1);
    if (it == breakpoints.end() || it->second.conditions.empty())
        return true;
    // A condition that can't run stops the thread, as GDB does
    return std::any_of(it->second.conditions.begin(), it->second.conditions.end(), [&](const BreakpointCondition &condition) {
        const std::optional<int64_t> value = run_agent_expression(condition, mem, cpu);
        return !value || *value != 0;
    });
}

GuestExit Debugger::step_over_breakpoint(CPUState &cpu) {
    const Address addr = cpu.get_pc() & ~1;
    {
        const auto lock = std::lock_guard(mutex);
        const auto it = breakpoints.find(addr);
        if (it == breakpoints.end())
            return cpu.run(CPUState::RunMode::single_step);
        const Breakpoint &bk = it->second;
        cpu.original_code_size = bk.thumb_mode ? sizeof(arm::THUMB_BKPT) : sizeof(arm::ARM_BKPT);
        std::memcpy(cpu.original_code.data(), bk.data, cpu.original_code_size);
    }
    // Only this thread's CPU sees the instruction, which the other threads find the breakpoint over
    cpu.original_code_addr = addr;
    cpu.invalidate_jit_cache(addr, arm::ARM_INSTRUCTION_SIZE);
    const GuestExit exit = cpu.run(CPUState::RunMode::single_step);
    cpu.original_code_size = 0;
    cpu.invalidate_jit_cache(addr, arm::ARM_INSTRUCTION_SIZE);
    return exit;
}

void Debugger::update_watches() {
    parent.set_memory_watch(memory_watched());
}

void Debugger::deinit() {
    std::lock_guard<std::mutex> lock(mutex);
    breakpoints.clear();
    remove_all_watchpoints();
}

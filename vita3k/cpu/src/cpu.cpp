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

#include <cpu/disasm/functions.h>
#include <cpu/impl/dynarmic_cpu.h>
#include <cpu/state.h>
#include <mem/ptr.h>
#include <util/types.h>

#include <algorithm>
#include <bit>
#include <memory>
#include <string>

CPUState::CPUState(MemState &mem, SceUID thread_id, std::size_t processor_id)
    : thread_id(thread_id)
    , mem(mem)
    , processor_id(processor_id) {}

CPUStatePtr init_cpu(bool cpu_opt, SceUID thread_id, std::size_t processor_id, MemState &mem) {
    CPUStatePtr cpu = std::make_unique<DynarmicCPU>(mem, thread_id, processor_id, cpu_opt);
    if (!init(cpu->disasm))
        return nullptr;
    return cpu;
}

void CPUState::set_pc(uint32_t val) {
    if (val & arm::THUMB_BIT) {
        set_cpsr(get_cpsr() | arm::CPSR_T);
        val &= ~arm::THUMB_BIT;
    } else {
        set_cpsr(get_cpsr() & ~arm::CPSR_T);
        val &= ~(arm::ARM_INSTRUCTION_SIZE - 1);
    }
    set_reg(arm::REG_PC, val);
}

std::optional<Address> CPUState::take_abort() {
    if (!abort_pending.exchange(false))
        return std::nullopt;
    return abort_fault_addr.load();
}

void CPUContext::place_call(MemState &mem, Address fn, Address return_pc, std::initializer_list<uint32_t> args) {
    set_pc(fn);
    set_lr(return_pc);
    for (size_t i = 0; i < std::min<size_t>(args.size(), arm::AAPCS_ARG_REG_COUNT); i++)
        cpu_registers[i] = args.begin()[i];
    if (args.size() > arm::AAPCS_ARG_REG_COUNT) {
        constexpr size_t stack_alignment = 16;
        const size_t stack_args_size = sizeof(uint32_t) * (args.size() - arm::AAPCS_ARG_REG_COUNT);
        const size_t stack_size = (stack_args_size + stack_alignment - 1) & ~(stack_alignment - 1);
        set_sp(get_sp() - static_cast<uint32_t>(stack_size));
        std::ranges::copy(args.begin() + arm::AAPCS_ARG_REG_COUNT, args.end(), Ptr<uint32_t>(get_sp()).get(mem));
    }
}

void CPUState::write_call_result(const CallResult &result) {
    if (result.in_s0) {
        set_float_reg(0, std::bit_cast<float>(result.regs[0]));
        return;
    }
    for (uint8_t i = 0; i < result.count; i++)
        set_reg(i, result.regs[i]);
    if (result.syscall) {
        constexpr uint32_t SYSCALL_SCRATCH = 0xDEADBEEF;
        for (uint8_t i = std::max<uint8_t>(result.count, 1); i < arm::AAPCS_ARG_REG_COUNT; i++)
            set_reg(i, SYSCALL_SCRATCH);
        set_reg(12, SYSCALL_SCRATCH);
    }
}

uint32_t CPUState::stack_alloc(size_t size) {
    const uint32_t new_sp = get_sp() - size;
    set_sp(new_sp);
    return new_sp;
}

void CPUState::stack_free(size_t size) {
    set_sp(get_sp() + size);
}

std::string CPUState::disassemble(uint64_t at, bool thumb, uint16_t *insn_size) {
    const uint8_t *const code = Ptr<const uint8_t>(static_cast<Address>(at)).get(mem);
    const size_t buffer_size = GiB(4) - at;
    return ::disassemble(disasm, code, buffer_size, at, thumb, insn_size);
}

std::string CPUState::disassemble(uint64_t at, uint16_t *insn_size) {
    return disassemble(at, is_thumb_mode(), insn_size);
}

static thread_local CPUState *current_cpu_state = nullptr;

void set_current_cpu_state(CPUState *state) {
    current_cpu_state = state;
}

CPUState *get_current_cpu_state() {
    return current_cpu_state;
}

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

#include "private.h"

#include <cpu/state.h>

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>

#include <fmt/format.h>

namespace gui {

void draw_thread_details_dialog(GuiState &gui, EmuEnvState &emuenv) {
    ThreadStateRef thread = emuenv.kernel.get_thread(gui.thread_watch_index);
    if (!thread) {
        gui.debug_menu.thread_details_dialog = false;
        return;
    }
    CPUState &cpu = *thread->cpu;

    ImGui::Begin("Thread Viewer", &gui.debug_menu.thread_details_dialog);

    uint32_t pc = cpu.get_pc();
    uint32_t sp = cpu.get_sp();
    uint32_t lr = cpu.get_lr();
    uint32_t registers[13];
    for (size_t a = 0; a < 13; a++)
        registers[a] = cpu.get_reg(static_cast<uint8_t>(a));

    // TODO: Add THUMB/ARM mode viewer. What arch is the cpu currently using?

    ImGui::Text("Name: %s (%x)", thread->name, gui.thread_watch_index);

    ImGui::Text("PC: %08x", pc);
    ImGui::Text("SP: %08x", sp);
    ImGui::Text("LR: %08x", lr);
    ImGui::Text("Executing: %s", cpu.disassemble(pc).c_str());
    ImGui::Separator();
    for (int a = 0; a < 6; a++) {
        ImGui::Text("r%02i: %08x   r%02i: %08x", a, registers[a], a + 6, registers[a + 6]);
    }
    ImGui::Text("r12: %08x", registers[12]);
    ImGui::Separator();
    for (int i = 0; i < 15; i++) {
        ImGui::Text("Stack %d: %08x", i, *Ptr<uint32_t>(sp + i * 4).get(emuenv.mem));
    }

    ImGui::End();
}

void draw_threads_dialog(GuiState &gui, EmuEnvState &emuenv) {
    ImGui::Begin("Threads", &gui.debug_menu.threads_dialog);
    ImGui::TextColored(GUI_COLOR_TEXT_TITLE,
        "%-16s %-32s   %-16s   %-16s", "ID", "Thread Name", "Status", "Stack Pointer");

    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);

    for (const auto &[id, th_state] : emuenv.kernel.threads) {
        std::string run_state;
        switch (th_state->get_status()) {
        case ThreadStatus::running:
            run_state = "Running";
            break;
        case ThreadStatus::waiting:
            run_state = "Waiting";
            break;
        case ThreadStatus::dormant:
            run_state = "Dormant";
            break;
        case ThreadStatus::suspended:
            run_state = "Suspended";
        }
        if (ImGui::Selectable(fmt::format("{:0>8X}         {:<32}   {:<16}   {:0>8X}",
                id, th_state->name, run_state, th_state->stack ? th_state->stack->mapped_base() : 0)
                    .c_str())) {
            gui.thread_watch_index = id;
            gui.debug_menu.thread_details_dialog = true;
        }
    }
    ImGui::End();
}

} // namespace gui

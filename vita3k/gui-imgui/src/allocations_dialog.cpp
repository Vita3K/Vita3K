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

#include <kernel/state.h>
#include <mem/functions.h>
#include <util/vector_utils.h>

#include <imgui_memory_editor.h>

#include <limits>

namespace gui {

static constexpr std::array<const char *, 2> blacklist = {
    "NULL",
    "export_sceGxmDisplayQueueAddEntry"
};

void draw_allocations_dialog(GuiState &gui, EmuEnvState &emuenv) {
    ImGui::Begin("Memory Allocations", &gui.debug_menu.allocations_dialog);

    {
        const std::lock_guard<std::mutex> lock(emuenv.mem.mutex);
        for (const auto &[generation_num, generation_name] : emuenv.mem.page_name_map) {
            if (vector_utils::contains(blacklist, generation_name))
                continue;

            const auto &page = emuenv.mem.alloc_table[generation_num];
            if (ImGui::TreeNode(fmt::format("{}: {}", generation_num, generation_name).c_str())) {
                ImGui::Text("Range 0x%08zx - 0x%08zx.", generation_num * KiB(4), (generation_num + page.size) * KiB(4));
                ImGui::Text("Size: %i KiB (%i page[s])", page.size * 4, page.size);
                if (ImGui::Selectable("View/Edit")) {
                    gui.memory_editor_start = generation_num * KiB(4);
                    gui.memory_editor_count = page.size * KiB(4);
                    gui.debug_menu.memory_editor_dialog = true;
                    gui.memory_editor.Open = true;
                }
                if (ImGui::Selectable("View Disassembly")) {
                    snprintf(gui.disassembly_address, sizeof(gui.disassembly_address), "%08zx", generation_num * KiB(4));
                    reevaluate_code(gui, emuenv);
                    gui.debug_menu.disassembly_dialog = true;
                }
                ImGui::TreePop();
            }
        }
    }

    if (gui.debug_menu.memory_editor_dialog) {
        if (gui.memory_editor.Open) {
            if (gui.memory_editor_start > std::numeric_limits<Address>::max()
                || gui.memory_editor_count > uint64_t{ 1 } + std::numeric_limits<Address>::max() - gui.memory_editor_start) {
                ImGui::TextUnformatted("The selected allocation is outside guest memory.");
            } else {
                struct Access {
                    EmuEnvState &emuenv;
                    Address base;
                    bool unavailable = false;
                } access{ emuenv, static_cast<Address>(gui.memory_editor_start) };
                gui.memory_editor.UserData = &access;
                gui.memory_editor.ReadFn = [](const ImU8 *, size_t offset, void *user_data) -> ImU8 {
                    auto &access = *static_cast<Access *>(user_data);
                    ImU8 value = 0;
                    if (!read_guest(access.emuenv.mem, &value, access.base + static_cast<Address>(offset), 1))
                        access.unavailable = true;
                    return value;
                };
                gui.memory_editor.WriteFn = [](ImU8 *, size_t offset, ImU8 value, void *user_data) {
                    auto &access = *static_cast<Access *>(user_data);
                    const Address addr = access.base + static_cast<Address>(offset);
                    if (!write_guest(access.emuenv.mem, addr, &value, 1)) {
                        access.unavailable = true;
                        return;
                    }
                    access.emuenv.kernel.invalidate_jit_cache(access.emuenv.mem, addr, 1);
                };
                gui.memory_editor.DrawWindow("Memory Editor", &access, gui.memory_editor_count, gui.memory_editor_start);
                gui.memory_editor.UserData = nullptr;
                if (access.unavailable)
                    ImGui::TextUnformatted("Some selected memory is no longer available.");
            }
        } else {
            gui.debug_menu.memory_editor_dialog = false;
        }
    }
    ImGui::End();
}

} // namespace gui

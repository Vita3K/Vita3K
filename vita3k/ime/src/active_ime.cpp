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

#include <ime/functions.h>

#include <dialog/state.h>
#include <emuenv/state.h>
#include <util/string_utils.h>

#include <cstdio>

bool is_ime_dialog_active(const EmuEnvState &emuenv) {
    std::lock_guard lock(emuenv.common_dialog.mutex);
    return emuenv.common_dialog.type == IME_DIALOG
        && emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING;
}

std::shared_ptr<Ime> get_ime_dialog_editor(const EmuEnvState &emuenv) {
    std::lock_guard lock(emuenv.common_dialog.mutex);
    return is_ime_dialog_active(emuenv) ? emuenv.common_dialog.active_ime : nullptr;
}

bool is_any_ime_active(const EmuEnvState &emuenv) {
    if (is_ime_dialog_active(emuenv))
        return true;
    std::lock_guard lock(emuenv.ime.mutex);
    return emuenv.ime.state;
}

void finish_ime_dialog(EmuEnvState &emuenv) {
    auto &dialog = emuenv.common_dialog;
    std::lock_guard<std::recursive_mutex> dialog_lock(dialog.mutex);
    if (!is_ime_dialog_active(emuenv) || !dialog.active_ime)
        return;
    auto &ime = *dialog.active_ime;
    std::lock_guard<std::mutex> ime_lock(ime.mutex);

    dialog.ime.entered_text = ime.str.substr(0, dialog.ime.max_length);
    const std::string utf8 = string_utils::utf16_to_utf8(ime.str);
    std::snprintf(dialog.ime.text, sizeof(dialog.ime.text), "%s", utf8.c_str());
    dialog.ime.status = SCE_IME_DIALOG_BUTTON_ENTER;
    dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
}

void cancel_ime_dialog(EmuEnvState &emuenv) {
    auto &dialog = emuenv.common_dialog;
    std::lock_guard<std::recursive_mutex> dialog_lock(dialog.mutex);
    if (!is_ime_dialog_active(emuenv) || !dialog.ime.cancelable)
        return;
    dialog.ime.status = SCE_IME_DIALOG_BUTTON_CLOSE;
    dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    dialog.result = SCE_COMMON_DIALOG_RESULT_USER_CANCELED;
}

bool submit_current_ime(EmuEnvState &emuenv) {
    std::lock_guard dialog_lock(emuenv.common_dialog.mutex);
    if (!is_any_ime_active(emuenv))
        return false;

    if (is_ime_dialog_active(emuenv)) {
        finish_ime_dialog(emuenv);
    } else {
        std::lock_guard<std::mutex> lock(emuenv.ime.mutex);
        emuenv.ime.queue_event(SCE_IME_EVENT_PRESS_ENTER);
    }

    return true;
}

bool dismiss_current_ime(EmuEnvState &emuenv) {
    std::lock_guard dialog_lock(emuenv.common_dialog.mutex);
    if (!is_any_ime_active(emuenv))
        return false;

    if (is_ime_dialog_active(emuenv)) {
        cancel_ime_dialog(emuenv);
        if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
            return false;
    } else {
        std::lock_guard<std::mutex> lock(emuenv.ime.mutex);
        emuenv.ime.queue_event(SCE_IME_EVENT_PRESS_CLOSE);
    }

    return true;
}

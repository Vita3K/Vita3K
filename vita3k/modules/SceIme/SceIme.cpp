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

#include <module/module.h>

#include <cpu/state.h>
#include <ime/functions.h>
#include <ime/types.h>
#include <kernel/memory.h>
#include <kernel/state.h>
#include <util/align.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>

#include <util/lock_and_find.h>

#ifdef __ANDROID__
#include <ime/keyboard.h>
#endif

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIme);

// The main memory an open IME takes, which is no block the app sees
static constexpr SceSize OPEN_CHARGE = KiB(16);
// Where the keyboard shows, which the open event reports
static constexpr SceImeRect KEYBOARD_RECT = { 0, 237, 960, 307 };

// Calls the app's SceImeEventHandler with arg and the event on the calling thread's stack, where a
// local of the call would be
static void call_event_handler(EmuEnvState &emuenv, SceUID thread_id, Ptr<void> arg, const SceImeEvent &e) {
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    const GuestStackAlloc local(*thread->cpu, align(sizeof(e), 8));
    *Ptr<SceImeEvent>(local.address()).get(emuenv.mem) = e;
    thread->call_guest(emuenv.ime.param.handler.address(), { arg.address(), local.address() });
}

EXPORT(SceInt32, sceImeClose) {
    TRACY_FUNC(sceImeClose);
    // The game can free its buffer after this, so no other thread may still copy the text to it
    const std::lock_guard buffer_lock(emuenv.ime.buffer_mutex);
    std::unique_lock lock(emuenv.ime.mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    emuenv.ime.state = false;
    emuenv.ime.events.clear();
    uncharge_part(*emuenv.kernel.obj_store.get<SysmemState>(), PhyMemPart::Game, OPEN_CHARGE);
    lock.unlock();

#ifdef __ANDROID__
    ime::set_keyboard_active(false);
#endif

    return 0;
}

EXPORT(SceInt32, sceImeOpen, SceImeParam *param) {
    TRACY_FUNC(sceImeOpen, param);
    std::unique_lock lock(emuenv.ime.mutex);
    if (emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_ALREADY_OPENED);

    // Without the lock, a read of guest memory can wait for the render thread, which takes it
    lock.unlock();
    const SceImeParam new_param = *param;
    const auto initial_text = new_param.initialText.cast<char16_t>().get(emuenv.mem);
    std::u16string text = initial_text ? initial_text : u"";

    lock.lock();
    // Another thread can have opened it meanwhile
    if (emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_ALREADY_OPENED);
    if (charge_part(*emuenv.kernel.obj_store.get<SysmemState>(), PhyMemPart::Game, OPEN_CHARGE))
        return RET_ERROR(SCE_IME_ERROR_CONNECTION_FAILED);
    emuenv.ime.caps_level = 0;
    emuenv.ime.caretIndex = 0;
    emuenv.ime.edit_text = {};
    emuenv.ime.enter_label.clear();
    emuenv.ime.str.clear();
    emuenv.ime.param = new_param;

    switch (emuenv.ime.param.enterLabel) {
    case SCE_IME_ENTER_LABEL_DEFAULT:
        emuenv.ime.enter_label = "Enter";
        break;
    case SCE_IME_ENTER_LABEL_SEND:
        emuenv.ime.enter_label = "Send";
        break;
    case SCE_IME_ENTER_LABEL_SEARCH:
        emuenv.ime.enter_label = "Search";
        break;
    case SCE_IME_ENTER_LABEL_GO:
        emuenv.ime.enter_label = "Go";
        break;
    default: break;
    }

    // The edited text goes to the app's buffer
    emuenv.ime.edit_text.str = emuenv.ime.param.inputTextBuffer;
    emuenv.ime.str = std::move(text);
    if (!emuenv.ime.str.empty())
        emuenv.ime.caretIndex = emuenv.ime.edit_text.caretIndex = emuenv.ime.edit_text.preeditIndex = static_cast<SceUInt32>(emuenv.ime.str.length());
    else
        emuenv.ime.caps_level = 1;

    emuenv.ime.events.push_back(SCE_IME_EVENT_OPEN);
    emuenv.ime.state = true;
    lock.unlock();

#ifdef __ANDROID__
    ime::set_keyboard_active(true);
#endif

    return 0;
}

EXPORT(SceInt32, sceImeSetCaret, const SceImeCaret *caret) {
    TRACY_FUNC(sceImeSetCaret, caret);
    std::unique_lock lock(emuenv.ime.mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (caret->index > emuenv.ime.str.length())
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);
    // The caret moves with no event
    emuenv.ime.caretIndex = emuenv.ime.edit_text.caretIndex = caret->index;
    lock.unlock();

#ifdef __ANDROID__
    // The keyboard overlay shows the caret where it is now
    ime::notify_ime_state_changed();
#endif

    return 0;
}

EXPORT(SceInt32, sceImeSetPreeditGeometry, const SceImePreeditGeometry *preedit) {
    TRACY_FUNC(sceImeSetPreeditGeometry, preedit);
    // Vita3K draws no preedit, and the call gives no event
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    return 0;
}

EXPORT(int, sceImeSetText, const SceWChar16 *text, SceUInt32 length) {
    TRACY_FUNC(sceImeSetText, text, length);
    return UNIMPLEMENTED();
}

EXPORT(SceInt32, sceImeUpdate) {
    TRACY_FUNC(sceImeUpdate);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);

    // The handler runs with the lock released, so it can call sceImeClose
    for (;;) {
        SceImeEvent event{};
        {
            const std::lock_guard buffer_lock(emuenv.ime.buffer_mutex);
            std::unique_lock lock(emuenv.ime.mutex);
            if (!emuenv.ime.state || emuenv.ime.events.empty())
                break;
            event.id = emuenv.ime.events.front();
            emuenv.ime.events.pop_front();
            const std::u16string text = emuenv.ime.str;
            SceWChar16 *buffer = emuenv.ime.edit_text.str.get(emuenv.mem);
            // The param is a union, so each event fills only its own field
            if (event.id == SCE_IME_EVENT_OPEN)
                event.param.rect = KEYBOARD_RECT;
            else if (event.id == SCE_IME_EVENT_UPDATE_CARET)
                event.param.caretIndex = emuenv.ime.caretIndex;
            else
                event.param.text = emuenv.ime.edit_text;
            lock.unlock();
            // Without that lock, a write to guest memory can wait for the render thread too
            std::ranges::copy_n(text.c_str(), text.size() + 1, buffer);
        }
        call_event_handler(emuenv, thread_id, emuenv.ime.param.arg, event);
    }

    return 0;
}

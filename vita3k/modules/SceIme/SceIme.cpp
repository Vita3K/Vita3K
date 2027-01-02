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
static bool call_event_handler(EmuEnvState &emuenv, SceUID thread_id, const SceImeParam &param, const SceImeEventData &e) {
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    const GuestStackAlloc local(*thread->cpu, align(sizeof(e), 8));
    if (!copy_to_guest(emuenv.mem, local.address(), &e, sizeof(e)))
        return false;
    return thread->call_guest(param.handler.address(), { param.arg.address(), local.address() }).has_value();
}

EXPORT(SceInt32, sceImeClose) {
    TRACY_FUNC(sceImeClose);
    std::unique_lock buffer_lock(emuenv.ime.buffer_mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    std::unique_lock lock(emuenv.ime.mutex);
    emuenv.ime.deinit();
    uncharge_part(*emuenv.kernel.obj_store.get<SysmemState>(), PhyMemPart::Game, OPEN_CHARGE);
    lock.unlock();
    buffer_lock.unlock();

#ifdef __ANDROID__
    ime::set_keyboard_active(is_ime_dialog_active(emuenv));
#endif

    return 0;
}

// The guest length counts UTF-16 code units. Stop at NUL even when the next page is unmapped.
static SceInt32 read_text(const MemState &mem, Address address, uint32_t length, uint32_t limit, std::u16string &out) {
    for (uint32_t i = 0; i < length; ++i) {
        char16_t ch;
        if (!copy_from_guest(mem, &ch, address, sizeof(ch)))
            return SCE_IME_ERROR_INVALID_POINTER;
        if (!ch)
            break;
        if (ch == u'\n' || ch == u'\r' || /* surrogates */ (ch >= 0xD800 && ch <= 0xDFFF))
            return SCE_IME_ERROR_INVALID_TEXT;
        if (i < limit)
            out.push_back(ch);
        if (address > UINT32_MAX - sizeof(ch)) [[unlikely]]
            return SCE_IME_ERROR_INVALID_POINTER;
        address += sizeof(ch);
    }
    return 0;
}

static bool write_text(const MemState &mem, const SceImeParam &param, const std::u16string &text, const SceImeEditText *edit = nullptr) {
    const auto bytes = static_cast<uint32_t>((text.size() + 1) * sizeof(SceWChar16));
    // The second half of the work area holds committed text during composition.
    const Address shadow = param.work.address() + IME_WORK_SIZE / 2;
    if (edit && edit->preeditLength) {
        const uint32_t prefix = edit->preeditIndex * sizeof(SceWChar16);
        const uint32_t suffix = edit->preeditIndex + edit->preeditLength;
        if ((prefix && !copy_to_guest(mem, shadow, text.data(), prefix))
            || !copy_to_guest(mem, shadow + prefix, text.c_str() + suffix, bytes - suffix * sizeof(SceWChar16)))
            return false;
    } else if (!copy_to_guest(mem, shadow, text.c_str(), bytes)) {
        return false;
    }
    return copy_to_guest(mem, param.inputTextBuffer.address(), text.c_str(), bytes);
}

EXPORT(SceInt32, sceImeOpen, SceImeParam *param) {
    TRACY_FUNC(sceImeOpen, param);
    auto &ime = emuenv.ime;
    std::unique_lock buffer_lock(ime.buffer_mutex);
    if (ime.state)
        return RET_ERROR(SCE_IME_ERROR_ALREADY_OPENED);
    if (!param)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);
    const SceImeParam new_param = *param;
    if (const auto error = ime_validate_param(new_param))
        return RET_ERROR(error);

    const auto bytes = (new_param.maxTextLength + SCE_IME_MAX_PREEDIT_LENGTH + 1) * sizeof(SceWChar16);
    if (!is_writable_addr_len(emuenv.mem, new_param.inputTextBuffer.address(), static_cast<uint32_t>(bytes))
        || !is_writable_addr_len(emuenv.mem, new_param.work.address(), IME_WORK_SIZE))
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);

    std::u16string initial_text;
    if (new_param.initialText) {
        if (const auto error = read_text(emuenv.mem, new_param.initialText.address(), new_param.maxTextLength, new_param.maxTextLength, initial_text))
            return RET_ERROR(error);
    }
    auto &sysmem = *emuenv.kernel.obj_store.get<SysmemState>();
    if (charge_part(sysmem, PhyMemPart::Game, OPEN_CHARGE))
        return RET_ERROR(SCE_IME_ERROR_CONNECTION_FAILED);

    static constexpr uint8_t zeros[IME_WORK_SIZE] = {};
    if (!copy_to_guest(emuenv.mem, new_param.work.address(), zeros, IME_WORK_SIZE)
        || !copy_to_guest(emuenv.mem, new_param.inputTextBuffer.address(), zeros, static_cast<uint32_t>(bytes))
        || !write_text(emuenv.mem, new_param, initial_text)) {
        uncharge_part(sysmem, PhyMemPart::Game, OPEN_CHARGE);
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    }

    std::unique_lock lock(ime.mutex);
    ime.deinit();
    ime.param = new_param;
    ime.caps_level = initial_text.empty() ? IME_CAPS_SHIFT : IME_CAPS_NONE;
    ++ime.session_id;
    ime.replace_text(std::move(initial_text));

    switch (new_param.enterLabel) {
    case SCE_IME_ENTER_LABEL_DEFAULT:
        ime.enter_label = "Enter";
        break;
    case SCE_IME_ENTER_LABEL_SEND:
        ime.enter_label = "Send";
        break;
    case SCE_IME_ENTER_LABEL_SEARCH:
        ime.enter_label = "Search";
        break;
    case SCE_IME_ENTER_LABEL_GO:
        ime.enter_label = "Go";
        break;
    default: break;
    }

    ime.state = true;
    ime.enqueue({ ImeInput::Kind::Open });
    lock.unlock();
    buffer_lock.unlock();

#ifdef __ANDROID__
    ime::set_keyboard_active(true);
#endif

    return 0;
}

EXPORT(SceInt32, sceImeSetCaret, const SceImeCaret *caret) {
    TRACY_FUNC(sceImeSetCaret, caret);
    std::unique_lock buffer_lock(emuenv.ime.buffer_mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (caret == nullptr)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);
    const auto index = caret->index;
    std::unique_lock lock(emuenv.ime.mutex);
    if (index > emuenv.ime.str.length())
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);
    emuenv.ime.set_caret(index);
    lock.unlock();
    buffer_lock.unlock();

#ifdef __ANDROID__
    // The keyboard overlay shows the caret where it is now
    ime::notify_ime_state_changed();
#endif

    return 0;
}

EXPORT(SceInt32, sceImeSetPreeditGeometry, const SceImePreeditGeometry *preedit) {
    TRACY_FUNC(sceImeSetPreeditGeometry, preedit);
    std::lock_guard buffer_lock(emuenv.ime.buffer_mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (!preedit || preedit->x >= 960 || preedit->y >= 544)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);
    return 0;
}

EXPORT(int, sceImeSetText, Ptr<const SceWChar16> text, SceUInt32 length) {
    TRACY_FUNC(sceImeSetText, text, length);
    auto &ime = emuenv.ime;
    std::unique_lock buffer_lock(ime.buffer_mutex);
    if (!text)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    if (!ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);

    std::u16string replacement;
    if (const auto error = read_text(emuenv.mem, text.address(), length, ime.param.maxTextLength, replacement))
        return RET_ERROR(error);
    if (!write_text(emuenv.mem, ime.param, replacement))
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);

    std::unique_lock lock(ime.mutex);
    ime.replace_text(std::move(replacement));
    lock.unlock();
    buffer_lock.unlock();

#ifdef __ANDROID__
    ime::notify_ime_state_changed();
#endif

    return 0;
}

// Pass guest addresses to the filter, including a writable UTF-16 capacity in units.
static bool filter_input(EmuEnvState &emuenv, SceUID thread_id, const SceImeParam &param, std::u16string &text) {
    constexpr uint32_t capacity = ImeServiceEvent::max_commit_units;
    struct FilterFrame {
        uint32_t length;
        char16_t output[capacity + 1];
        char16_t source[capacity + 1];
    };
    FilterFrame frame{};
    frame.length = capacity;
    std::ranges::copy(text, frame.source);
    const auto thread = emuenv.kernel.get_thread(thread_id);
    const GuestStackAlloc local(*thread->cpu, align(sizeof(frame), 8));
    const auto base = local.address();
    if (!copy_to_guest(emuenv.mem, base, &frame, sizeof(frame)))
        return false;

    const auto result = thread->call_guest(param.filter.address(), { static_cast<Address>(base + offsetof(FilterFrame, output)), base, static_cast<Address>(base + offsetof(FilterFrame, source)), static_cast<uint32_t>(text.size()) });
    if (!result)
        return false;
    // Vita libime keeps the original input when the filter returns zero.
    if (*result != 0) {
        if (!copy_from_guest(emuenv.mem, &frame, base, sizeof(frame)))
            return false;
        frame.output[std::min(frame.length, capacity)] = 0;
        text.assign(frame.output);
    }
    return true;
}

EXPORT(SceInt32, sceImeUpdate) {
    TRACY_FUNC(sceImeUpdate);
    auto &ime = emuenv.ime;
    std::unique_lock buffer_lock(ime.buffer_mutex);
    std::unique_lock lock(ime.mutex);
    if (!ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (ime.updating)
        return 0;

    // Don't consume input enqueued by a callback until the next poll.
    Ime::Batch batch{};
    const auto count = ime.begin_poll(batch);
    if (!count)
        return 0;

    using Kind = ImeInput::Kind;
    const auto session = ime.session_id;
    const auto param = ime.param;
    const auto active = [&] { return ime.state && ime.session_id == session; };
    SceInt32 status = 0;
    bool changed = false;
    ime.updating = true;
    const auto dispatch = [&](const SceImeEventData &event) {
        if (event.id == SCE_IME_EVENT_UPDATE_TEXT) {
            // The button callback hides the span, but the shadow still excludes it.
            const auto text = ime.str;
            auto edit = event.param.text;
            if (ime.retained_preedit_length) {
                edit.preeditIndex = ime.edit_text.preeditIndex;
                edit.preeditLength = ime.retained_preedit_length;
            }
            lock.unlock();
            const bool written = write_text(emuenv.mem, param, text, &edit);
            lock.lock();
            if (!written) {
                status = SCE_IME_ERROR_INVALID_POINTER;
                return false;
            }
            changed = true;
        } else if (event.id == SCE_IME_EVENT_UPDATE_CARET) {
            changed = true;
        }
        lock.unlock();
        buffer_lock.unlock();
        const bool ok = call_event_handler(emuenv, thread_id, param, event);
        buffer_lock.lock();
        lock.lock();
        if (!ok)
            status = SCE_IME_ERROR_INTERNAL;
        return ok && active();
    };

    const auto apply = [&](ImeInput &input) {
        if (input.kind == Kind::Commit && param.filter) {
            lock.unlock();
            buffer_lock.unlock();
            const bool ok = filter_input(emuenv, thread_id, param, input.text);
            buffer_lock.lock();
            lock.lock();
            if (!active())
                return false;
            if (!ok) {
                status = SCE_IME_ERROR_INTERNAL;
                return false;
            }
        }
        const auto event = ime.apply_input(input);
        return !event || dispatch(*event);
    };

    for (size_t i = 0; i < count && active(); ++i) {
        auto input = batch[i].decode();
        if (input.kind == Kind::Open) {
            SceImeEventData open{};
            open.id = SCE_IME_EVENT_OPEN;
            open.param.rect = KEYBOARD_RECT;
            if (!dispatch(open))
                break;
            // The handler may have called sceImeSetText.
            ime.set_caret(static_cast<uint32_t>(ime.str.size()));
            if (!dispatch(ime.text_event()))
                break;
            continue;
        }

        auto &edit_text = ime.edit_text;
        if (input.kind == Kind::Enter || input.kind == Kind::Close) {
            if (edit_text.preeditLength) {
                // End composition without erasing the visible text.
                ime.retained_preedit_length = edit_text.preeditLength;
                edit_text.preeditLength = 0;
                edit_text.editIndex = 0;
                edit_text.editLengthChange = 0;
                if (!dispatch(ime.text_event()))
                    break;
            }
            SceImeEventData button{};
            button.id = input.kind == Kind::Enter ? SCE_IME_EVENT_PRESS_ENTER : SCE_IME_EVENT_PRESS_CLOSE;
            if (!dispatch(button))
                break;
            continue;
        }
        // Leaving the preedit commits it before processing the arrow. Within
        // the span the plugin only updates the relative preedit caret.
        const auto start = edit_text.preeditIndex;
        if (ime.arrow_leaves_preedit(input.kind)) {
            ImeInput commit{ Kind::Commit, ime.str.substr(start, edit_text.preeditLength) };
            commit.preserve_caret = true;
            if (!apply(commit))
                break;
        }
        // Deleting the last preedit character produces an empty COMMIT,
        // which must pass through the guest filter like any other commit.
        const auto span = edit_text.preeditLength ? edit_text.preeditLength : ime.retained_preedit_length;
        if (input.kind == Kind::Backspace && span && ime.caretIndex == start + span && ime.previous_caret_index() == start)
            input.kind = Kind::Commit;
        if (!apply(input))
            break;
    }
    ime.updating = false;
    lock.unlock();
    buffer_lock.unlock();

#ifdef __ANDROID__
    if (changed)
        ime::notify_ime_state_changed();
#else
    (void)changed;
#endif

    return status;
}

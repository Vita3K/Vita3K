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

#include <algorithm>
#include <string_view>

SceInt32 ime_validate_param(const SceImeParam &p) {
    if (p.inputMethod)
        return SCE_IME_ERROR_INVALID_INPUT_METHOD;
    if (p.supportedLanguages & ~0xFFFFFULL)
        return SCE_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;
    if (static_cast<uint32_t>(p.languagesForced) > 1)
        return SCE_IME_ERROR_INVALID_PARAM;
    if (p.type > (p.sdkVersion <= 0x02100000 ? SCE_IME_TYPE_EXTENDED_NUMBER : SCE_IME_TYPE_MAIL))
        return SCE_IME_ERROR_INVALID_TYPE;
    if (p.option & ~0b110u)
        return SCE_IME_ERROR_INVALID_OPTION;
    if (!p.work || p.work.address() % 4 != 0)
        return SCE_IME_ERROR_INVALID_WORK;
    if (!p.handler)
        return SCE_IME_ERROR_INVALID_HANDLER;
    if (!p.maxTextLength || p.maxTextLength > (p.sdkVersion <= 0x02000000 ? 512u : SCE_IME_MAX_TEXT_LENGTH))
        return SCE_IME_ERROR_INVALID_MAX_TEXT_LENGTH;
    if (!p.inputTextBuffer)
        return SCE_IME_ERROR_INVALID_INPUT_TEXT_BUFFER;
    if (p.enterLabel > SCE_IME_ENTER_LABEL_GO)
        return SCE_IME_ERROR_INVALID_ENTER_LABEL;
    for (auto byte : p.reserved)
        if (byte)
            return SCE_IME_ERROR_INVALID_RESERVED;

    const uint64_t work = p.work.address();
    const uint64_t text = p.inputTextBuffer.address();
    const uint64_t bytes = (p.maxTextLength + SCE_IME_MAX_PREEDIT_LENGTH + 1) * sizeof(SceWChar16);
    if (text < work + IME_WORK_SIZE && work < text + bytes)
        return SCE_IME_ERROR_INVALID_PARAM;
    return 0;
}

using InputKind = ImeInput::Kind;

// A host paste may be longer than one service record. Keep UTF-16 pairs intact.
static size_t prefix_length(std::u16string_view text, size_t limit) {
    auto count = std::min(text.size(), limit);
    if (count && count < text.size() && text[count - 1] >= 0xD800 && text[count - 1] <= 0xDBFF
        && text[count] >= 0xDC00 && text[count] <= 0xDFFF)
        --count;
    return count;
}

void Ime::replace_text(std::u16string text) {
    retained_preedit_length = 0;
    str = std::move(text);
    edit_text = {};
    edit_text.str = param.inputTextBuffer;
    caretIndex = edit_text.caretIndex = edit_text.preeditIndex = static_cast<uint32_t>(str.size());
}

ImeInput ImeServiceEvent::decode() const {
    if (kind == InputKind::Preedit)
        return { kind, preedit.text, static_cast<int32_t>(preedit.caret) };
    if (kind == InputKind::Commit)
        return { kind, text };
    return { kind };
}

bool Ime::enqueue(const ImeInput &input) {
    if (inputs.size() >= queue_capacity)
        return false;

    ImeServiceEvent event{ input.kind };
    if (input.kind == InputKind::Preedit) {
        const auto count = prefix_length(input.text, SCE_IME_MAX_PREEDIT_LENGTH);
        const auto offset = input.cursor < 0 ? count : std::min<size_t>(input.cursor, count);
        event.preedit = {};
        std::copy_n(input.text.data(), count, event.preedit.text);
        event.preedit.caret = static_cast<uint32_t>(prefix_length(input.text, offset));
    } else if (input.kind == InputKind::Commit) {
        const auto count = prefix_length(input.text, ImeServiceEvent::max_commit_units);
        std::copy_n(input.text.data(), count, event.text);
    }
    inputs.push_back(event);
    return true;
}

size_t Ime::begin_poll(Batch &batch) {
    // Model one outstanding IPMI request. Opening the session does not issue it.
    if (!request_pending) {
        request_pending = true;
        return 0;
    }
    size_t count = 0;
    // A host IME has no VSH leave-preedit request. Cancel on the next update
    // when the guest moves outside the inclusive composition range.
    if (edit_text.preeditLength && (caretIndex < edit_text.preeditIndex || caretIndex > edit_text.preeditIndex + edit_text.preeditLength)) {
        ImeServiceEvent cancel{ InputKind::Preedit };
        cancel.preedit = {};
        batch[count++] = cancel;
    }
    // Free the entire batch before any filter or handler can enqueue more work.
    while (count < batch.size() && !inputs.empty()) {
        batch[count++] = inputs.front();
        inputs.pop_front();
    }
    return count;
}

uint32_t Ime::previous_caret_index() const {
    return caretIndex ? static_cast<uint32_t>(prefix_length(str, caretIndex - 1)) : 0;
}

bool Ime::arrow_leaves_preedit(ImeInput::Kind kind) const {
    if (!edit_text.preeditLength)
        return false;

    // At the outer text boundaries the arrow cannot leave the composition.
    const auto start = edit_text.preeditIndex;
    if (kind == InputKind::Left)
        return caretIndex == start && caretIndex > 0;
    return kind == InputKind::Right && caretIndex == start + edit_text.preeditLength && caretIndex < str.size();
}

void Ime::set_caret(uint32_t index) {
    index = static_cast<uint32_t>(prefix_length(str, index));
    if (!edit_text.preeditLength && !retained_preedit_length)
        edit_text.preeditIndex = index;
    caretIndex = edit_text.caretIndex = index;
}

SceImeEventData Ime::text_event() const {
    SceImeEventData event{};
    event.id = SCE_IME_EVENT_UPDATE_TEXT;
    event.param.text = edit_text;
    if (!edit_text.preeditLength)
        event.param.text.preeditIndex = 0;
    return event;
}

std::optional<SceImeEventData> Ime::apply_input(const ImeInput &input) {
    const uint32_t old_caret = edit_text.caretIndex;
    // SceIme rebuilds PREEDIT and COMMIT from the shadow even after a
    // button event. The visible span still occupies its original position.
    const auto retained_start = edit_text.preeditIndex;
    const auto retained_end = retained_start + retained_preedit_length;
    const bool edits_retained = (input.kind == InputKind::Backspace && old_caret > retained_start && old_caret <= retained_end)
        || (input.kind == InputKind::DeleteForward && old_caret >= retained_start && old_caret < retained_end);
    if (retained_preedit_length && (edits_retained || input.kind == InputKind::Preedit || input.kind == InputKind::Commit)) {
        edit_text.preeditLength = retained_preedit_length;
        retained_preedit_length = 0;
    }
    const bool composing = edit_text.preeditLength != 0;
    edit_text.editIndex = 0;
    edit_text.editLengthChange = 0;

    // The plugin edits its preedit in place. Moving inside it produces a
    // PREEDIT record, not a guest caret event or a cancellation.
    if (composing && (input.kind == InputKind::Backspace || input.kind == InputKind::Left || input.kind == InputKind::Right)) {
        const auto start = edit_text.preeditIndex;
        const auto end = start + edit_text.preeditLength;
        if (old_caret < start || old_caret > end)
            return std::nullopt;
        const bool right = input.kind == InputKind::Right;
        if (old_caret == (right ? end : start))
            return std::nullopt;
        auto target = right ? static_cast<uint32_t>(prefix_length(str, old_caret + 1)) : previous_caret_index();
        if (right && target == old_caret)
            target += 2;
        if (input.kind == InputKind::Backspace) {
            str.erase(target, old_caret - target);
            edit_text.preeditLength -= old_caret - target;
        }
        set_caret(target);
        return text_event();
    }

    if (input.kind == InputKind::DeleteForward) {
        if (old_caret >= str.size())
            return std::nullopt;

        const auto start = edit_text.preeditIndex;
        const auto end = start + edit_text.preeditLength;
        if (composing && old_caret >= start && old_caret < end) {
            // The plugin updates the preedit itself before resorting to 0x106.
            const auto count = prefix_length(str, old_caret + 1) == old_caret ? 2u : 1u;
            str.erase(old_caret, count);
            edit_text.preeditLength -= count;
            return text_event();
        }

        // Service event 0x106 erases after the preedit and reports the old caret.
        const auto index = composing ? end : old_caret;
        if (index >= str.size())
            return std::nullopt;
        const int count = prefix_length(str, index + 1) == index ? 2 : 1;
        if (retained_preedit_length && index < retained_start)
            edit_text.preeditIndex -= count;
        str.erase(index, count);
        // A guest callback may have moved the caret past the preedit mid-batch.
        if (old_caret > index)
            set_caret(old_caret - count);
        edit_text.editIndex = old_caret;
        edit_text.editLengthChange = -count;
        return text_event();
    }

    if (composing) {
        const auto start = edit_text.preeditIndex;
        const auto end = start + edit_text.preeditLength;
        // Removing just the composing span recovers the committed text.
        str.erase(start, edit_text.preeditLength);
        edit_text.preeditLength = 0;
        set_caret(old_caret > end ? old_caret - (end - start) : std::min(old_caret, start));
    }

    const auto remaining = param.maxTextLength - std::min<size_t>(param.maxTextLength, str.size());
    switch (input.kind) {
    case InputKind::Commit: {
        const auto count = static_cast<uint32_t>(prefix_length(input.text, remaining));
        const auto start = caretIndex;
        str.insert(start, input.text, 0, count);
        edit_text.editIndex = start;
        edit_text.editLengthChange = static_cast<int32_t>(count);
        // Host commits advance past the inserted text. Arrows commit before moving.
        const auto end = start + count;
        set_caret(input.preserve_caret ? std::min(old_caret, end) : end);
        break;
    }
    case InputKind::Preedit: {
        const auto excess = std::min<size_t>(SCE_IME_MAX_PREEDIT_LENGTH, str.size() - std::min<size_t>(str.size(), param.maxTextLength));
        const size_t limit = state ? SCE_IME_MAX_PREEDIT_LENGTH - excess : remaining;
        const auto count = prefix_length(input.text, limit);
        if (!count)
            return composing ? std::optional{ text_event() } : std::nullopt;
        edit_text.preeditIndex = caretIndex;
        edit_text.preeditLength = static_cast<uint32_t>(count);
        str.insert(caretIndex, input.text, 0, count);
        const size_t offset = input.cursor < 0 ? count : std::min<size_t>(input.cursor, count);
        set_caret(edit_text.preeditIndex + static_cast<uint32_t>(prefix_length(input.text, offset)));
        break;
    }
    case InputKind::Left:
    case InputKind::Right: {
        const bool right = input.kind == InputKind::Right;
        if (right ? caretIndex >= str.size() : caretIndex == 0)
            return std::nullopt;
        size_t target = right ? caretIndex + 1 : caretIndex - 1;
        if (prefix_length(str, target) != target)
            right ? ++target : --target;
        set_caret(static_cast<uint32_t>(target));
        SceImeEventData event{};
        event.id = SCE_IME_EVENT_UPDATE_CARET;
        event.param.caretIndex = caretIndex;
        return event;
    }
    case InputKind::Backspace: {
        if (!caretIndex)
            return std::nullopt;
        const auto start = previous_caret_index();
        const auto removed = caretIndex - start;
        if (retained_preedit_length && start < retained_start)
            edit_text.preeditIndex -= removed;
        str.erase(start, removed);
        edit_text.editIndex = start;
        edit_text.editLengthChange = -static_cast<int32_t>(removed);
        set_caret(start);
        break;
    }
    default:
        return std::nullopt;
    }
    return text_event();
}

static void submit(Ime &ime, ImeInput input) {
    if (ime.state) {
        ime.enqueue(input);
        return;
    }

    if (ime.arrow_leaves_preedit(input.kind)) {
        ime.edit_text.preeditLength = 0;
        ime.edit_text.preeditIndex = ime.caretIndex;
    }
    ime.apply_input(input);
}

void ime_commit_text(Ime &ime, const std::u16string &text) {
    if (text.empty())
        return;
    if (!ime.state) {
        ime.apply_input({ InputKind::Commit, text });
        return;
    }

    std::u16string_view remaining(text);
    while (!remaining.empty()) {
        // Guest filters receive at most 30 units. Unfiltered commits can carry 90.
        const auto count = prefix_length(remaining, ime.param.filter ? SCE_IME_MAX_PREEDIT_LENGTH : ImeServiceEvent::max_commit_units);
        if (!ime.enqueue({ InputKind::Commit, std::u16string(remaining.substr(0, count)) }))
            break;
        remaining.remove_prefix(count);
    }
}

void ime_set_preedit(Ime &ime, const std::u16string &preedit, int32_t cursor) {
    const auto count = ime.state ? prefix_length(preedit, SCE_IME_MAX_PREEDIT_LENGTH) : preedit.size();
    submit(ime, { InputKind::Preedit, preedit.substr(0, count), cursor });
}

void ime_cursor_left(Ime &ime) {
    submit(ime, { InputKind::Left });
}

void ime_cursor_right(Ime &ime) {
    submit(ime, { InputKind::Right });
}

void ime_backspace(Ime &ime) {
    submit(ime, { InputKind::Backspace });
}

void ime_delete_forward(Ime &ime) {
    submit(ime, { InputKind::DeleteForward });
}

std::vector<std::pair<SceImeLanguage, std::string>>::const_iterator
get_ime_lang_index(Ime &ime, SceImeLanguage lang) {
    return std::ranges::find_if(ime.lang.ime_keyboards,
        [&](const auto &l) { return l.first == lang; });
}

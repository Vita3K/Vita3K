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

#include <ime/types.h>

#include <array>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct ImeLangState {
    std::vector<std::pair<SceImeLanguage, std::string>> ime_keyboards = {
        { SCE_IME_LANGUAGE_DANISH, "Danish" }, { SCE_IME_LANGUAGE_GERMAN, "German" },
        { SCE_IME_LANGUAGE_ENGLISH_GB, "English (United Kingdom)" }, { SCE_IME_LANGUAGE_ENGLISH_US, "English (United States)" },
        { SCE_IME_LANGUAGE_SPANISH, "Spanish" }, { SCE_IME_LANGUAGE_FRENCH, "French" },
        { SCE_IME_LANGUAGE_ITALIAN, "Italian" }, { SCE_IME_LANGUAGE_DUTCH, "Dutch" },
        { SCE_IME_LANGUAGE_NORWEGIAN, "Norwegian" }, { SCE_IME_LANGUAGE_POLISH, "Polish" },
        { SCE_IME_LANGUAGE_PORTUGUESE_BR, "Portuguese (Brazil)" }, { SCE_IME_LANGUAGE_PORTUGUESE_PT, "Portuguese (Portugal)" },
        { SCE_IME_LANGUAGE_RUSSIAN, "Russian" }, { SCE_IME_LANGUAGE_FINNISH, "Finnish" },
        { SCE_IME_LANGUAGE_SWEDISH, "Swedish" }, { SCE_IME_LANGUAGE_TURKISH, "Turkish" },
        { SCE_IME_LANGUAGE_JAPANESE, "Japanese" }, { SCE_IME_LANGUAGE_KOREAN, "Korean" },
        { SCE_IME_LANGUAGE_SIMPLIFIED_CHINESE, "Chinese (Simplified)" },
        { SCE_IME_LANGUAGE_TRADITIONAL_CHINESE, "Chinese (Traditional)" }
    };
};

// Host input represents service operations, not callbacks or complete text snapshots.
struct ImeInput {
    enum class Kind : uint32_t {
        Open = SCE_IME_EVENT_OPEN,
        Close = SCE_IME_EVENT_PRESS_CLOSE,
        Enter = SCE_IME_EVENT_PRESS_ENTER,
        Preedit = 0x100,
        Commit = 0x101,
        Backspace = 0x103,
        DeleteForward = 0x106,
        // Host-only commands, outside the firmware event range.
        Left = 0x10000,
        Right
    };

    Kind kind;
    std::u16string text;
    int32_t cursor = -1;
    bool preserve_caret = false;
};

// The service copies a whole record before the guest can run its callback.
struct ImeServiceEvent {
    static constexpr uint32_t max_commit_units = 90;

    struct Preedit {
        char16_t text[32];
        uint32_t caret;
    };

    ImeInput::Kind kind;
    union {
        char16_t text[92]{};
        Preedit preedit;
    };

    ImeInput decode() const;
};

struct Ime {
    static constexpr size_t batch_size = 10;
    static constexpr size_t queue_capacity = 100;

    using Batch = std::array<ImeServiceEvent, batch_size>;

    ImeLangState lang;
    // Take buffer_mutex before mutex. It keeps the session and its guest
    // buffers stable while memory faults can block on the renderer.
    std::mutex buffer_mutex;
    std::mutex mutex;

    bool state = false;
    SceImeEditText edit_text{};
    SceImeParam param{};
    std::string enter_label;
    std::u16string str;
    uint32_t caps_level = 0;
    uint32_t caretIndex = 0;
    uint64_t session_id = 0;
    // Enter/Close ends the underline but leaves the uncommitted span visible.
    uint32_t retained_preedit_length = 0;

    std::deque<ImeServiceEvent> inputs;
    bool request_pending = false;
    // Owned by sceImeUpdate, even across close/reopen from a callback.
    bool updating = false;

    bool enqueue(const ImeInput &input);

    bool queue_event(SceImeEvent id) {
        return state && enqueue({ id == SCE_IME_EVENT_PRESS_ENTER ? ImeInput::Kind::Enter : ImeInput::Kind::Close });
    }

    void replace_text(std::u16string text);
    size_t begin_poll(Batch &batch);
    uint32_t previous_caret_index() const;
    bool arrow_leaves_preedit(ImeInput::Kind kind) const;
    void set_caret(uint32_t index);
    SceImeEventData text_event() const;
    std::optional<SceImeEventData> apply_input(const ImeInput &input);

    void clear_events() {
        inputs.clear();
        request_pending = false;
    }

    void deinit() {
        state = false;
        edit_text = {};
        param = {};
        enter_label.clear();
        str.clear();
        retained_preedit_length = 0;
        caps_level = 0;
        caretIndex = 0;
        clear_events();
    }
};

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

#include <mem/ptr.h>
#include <util/types.h>

#define SCE_IME_MAX_PREEDIT_LENGTH 30
#define SCE_IME_MAX_TEXT_LENGTH 2048

enum SceImeLanguage {
    SCE_IME_LANGUAGE_DANISH = 0x00000001ULL,
    SCE_IME_LANGUAGE_GERMAN = 0x00000002ULL,
    SCE_IME_LANGUAGE_ENGLISH_US = 0x00000004ULL,
    SCE_IME_LANGUAGE_SPANISH = 0x00000008ULL,
    SCE_IME_LANGUAGE_FRENCH = 0x00000010ULL,
    SCE_IME_LANGUAGE_ITALIAN = 0x00000020ULL,
    SCE_IME_LANGUAGE_DUTCH = 0x00000040ULL,
    SCE_IME_LANGUAGE_NORWEGIAN = 0x00000080ULL,
    SCE_IME_LANGUAGE_POLISH = 0x00000100ULL,
    SCE_IME_LANGUAGE_PORTUGUESE_PT = 0x00000200ULL,
    SCE_IME_LANGUAGE_RUSSIAN = 0x00000400ULL,
    SCE_IME_LANGUAGE_FINNISH = 0x00000800ULL,
    SCE_IME_LANGUAGE_SWEDISH = 0x00001000ULL,
    SCE_IME_LANGUAGE_JAPANESE = 0x00002000ULL,
    SCE_IME_LANGUAGE_KOREAN = 0x00004000ULL,
    SCE_IME_LANGUAGE_SIMPLIFIED_CHINESE = 0x00008000ULL,
    SCE_IME_LANGUAGE_TRADITIONAL_CHINESE = 0x00010000ULL,
    SCE_IME_LANGUAGE_PORTUGUESE_BR = 0x00020000ULL,
    SCE_IME_LANGUAGE_ENGLISH_GB = 0x00040000ULL,
    SCE_IME_LANGUAGE_TURKISH = 0x00080000ULL
};

enum SceImeType {
    SCE_IME_TYPE_DEFAULT = 0,
    SCE_IME_TYPE_BASIC_LATIN = 1,
    SCE_IME_TYPE_NUMBER = 2,
    SCE_IME_TYPE_EXTENDED_NUMBER = 3,
    SCE_IME_TYPE_URL = 4,
    SCE_IME_TYPE_MAIL = 5
};

enum SceImeEvent {
    SCE_IME_EVENT_OPEN = 0,
    SCE_IME_EVENT_UPDATE_TEXT = 1,
    SCE_IME_EVENT_UPDATE_CARET = 2,
    SCE_IME_EVENT_CHANGE_SIZE = 3,
    SCE_IME_EVENT_PRESS_CLOSE = 4,
    SCE_IME_EVENT_PRESS_ENTER = 5,
};

enum SceImeEnterLabel {
    SCE_IME_ENTER_LABEL_DEFAULT = 0,
    SCE_IME_ENTER_LABEL_SEND = 1,
    SCE_IME_ENTER_LABEL_SEARCH = 2,
    SCE_IME_ENTER_LABEL_GO = 3
};

enum SceImeErrorCode : uint32_t {
    SCE_IME_ERROR_ALREADY_OPENED = 0x80100700,
    SCE_IME_ERROR_NOT_OPENED = 0x80100701,
    SCE_IME_ERROR_INVALID_POINTER = 0x80100702,
    SCE_IME_ERROR_INVALID_PARAM = 0x80100703,
    SCE_IME_ERROR_NO_MEMORY = 0x80100704,
    SCE_IME_ERROR_CONNECTION_FAILED = 0x80100705,
    SCE_IME_ERROR_INVALID_TEXT = 0x80100706,
    SCE_IME_ERROR_TOO_MANY_REQUESTS = 0x80100707,
    SCE_IME_ERROR_INVALID_SIZE = 0x80100710,
    SCE_IME_ERROR_INVALID_INPUT_METHOD = 0x80100712,
    SCE_IME_ERROR_INVALID_SUPPORTED_LANGUAGES = 0x80100713,
    SCE_IME_ERROR_INVALID_TYPE = 0x80100714,
    SCE_IME_ERROR_INVALID_OPTION = 0x80100715,
    SCE_IME_ERROR_INVALID_WORK = 0x80100716,
    SCE_IME_ERROR_INVALID_ARG = 0x80100717,
    SCE_IME_ERROR_INVALID_HANDLER = 0x80100718,
    SCE_IME_ERROR_INVALID_MAX_TEXT_LENGTH = 0x80100719,
    SCE_IME_ERROR_INVALID_INPUT_TEXT_BUFFER = 0x8010071A,
    SCE_IME_ERROR_INVALID_RESERVED = 0x8010071B,
    SCE_IME_ERROR_INVALID_ENTER_LABEL = 0x8010071C,
    SCE_IME_ERROR_INTERNAL = 0x80100750
};

struct SceImeRect {
    SceUInt32 x;
    SceUInt32 y;
    SceUInt32 width;
    SceUInt32 height;
};

struct SceImeEditText {
    SceUInt32 preeditIndex;
    SceUInt32 preeditLength;
    SceUInt32 caretIndex;
    Ptr<SceWChar16> str;
    SceUInt32 editIndex;
    SceInt32 editLengthChange;
};

union SceImeEventParam {
    SceImeRect rect;
    SceImeEditText text;
    SceUInt32 caretIndex;
    SceUChar8 reserved[40];
};

struct SceImeEventData {
    SceUInt32 id;
    SceImeEventParam param;
};

static_assert(sizeof(SceImeEventData) == 0x2C);

struct SceImeCaret {
    SceUInt32 x;
    SceUInt32 y;
    SceUInt32 height;
    SceUInt32 index;
};

struct SceImePreeditGeometry {
    SceUInt32 x;
    SceUInt32 y;
    SceUInt32 height;
};

enum ImeCapsLevel {
    IME_CAPS_NONE = 0,
    IME_CAPS_SHIFT = 1,
    IME_CAPS_LOCK = 2
};

enum ImeRow {
    IME_ROW_FIRST = 1,
    IME_ROW_SECOND = 2,
    IME_ROW_THIRD = 3
};

typedef void (*SceImeEventHandler)(void *arg, const SceImeEventData *e);

typedef SceInt32 (*SceImeTextFilter)(
    SceWChar16 *outText,
    SceUInt32 *outTextLength,
    const SceWChar16 *srcText,
    SceUInt32 srcTextLength);

struct SceImeParam {
    SceUInt32 sdkVersion;
    SceUInt32 inputMethod;
    SceUInt64 supportedLanguages;
    SceBool languagesForced;
    SceUInt32 type;
    SceUInt32 option;
    Ptr<void> work;
    Ptr<void> arg;
    Ptr<SceImeEventHandler> handler;
    Ptr<SceImeTextFilter> filter;
    Ptr<SceWChar16> initialText;
    SceUInt32 maxTextLength;
    Ptr<SceWChar16> inputTextBuffer;
    SceUChar8 enterLabel;
    SceUChar8 reserved[7];
};

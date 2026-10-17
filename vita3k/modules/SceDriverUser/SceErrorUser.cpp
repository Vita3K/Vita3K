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

#include <../SceError/SceError.h>

TRACY_MODULE_NAME(SceErrorUser);

EXPORT(SceInt32, sceErrorGetExternalString, Ptr<char> result, uint32_t err) {
    TRACY_FUNC(sceErrorGetExternalString, result.address(), err);
    return CALL_EXPORT(_sceErrorGetExternalString, result, err);
}

EXPORT(int, sceErrorHistoryClearError) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceErrorHistoryGetError) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceErrorHistoryPostError, Ptr<const SceErrorHistoryPostInfo> info) {
    TRACY_FUNC(sceErrorHistoryPostError, info.address());
    return CALL_EXPORT(_sceErrorHistoryPostError, info);
}

EXPORT(int, sceErrorHistorySetDefaultFormat, Ptr<const SceErrorDefaultFormat> format) {
    TRACY_FUNC(sceErrorHistorySetDefaultFormat, format.address());
    return CALL_EXPORT(_sceErrorHistorySetDefaultFormat, format);
}

EXPORT(int, sceErrorHistoryUpdateSequenceInfo) {
    return UNIMPLEMENTED();
}

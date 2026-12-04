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

#include <atomic>

EXPORT(int, sceNpBandwidthTestAbort) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBandwidthTestGetStatus) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBandwidthTestInitStart) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBandwidthTestShutdown) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupAbortRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupAvatarImage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupAvatarImageAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupCreateRequest) {
    return UNIMPLEMENTED();
}

// Returns the new context id. Games create a lookup context while going online and treat 0 as
// a failure: LittleBigPlanet PS Vita then counts its connection as failed. Lookups themselves are
// still not implemented.
EXPORT(int, sceNpLookupCreateTitleCtx) {
    static std::atomic<int> next_ctx_id = 1;
    STUBBED("Ever increasing ctx id");
    return next_ctx_id++;
}

EXPORT(int, sceNpLookupDeleteRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupDeleteTitleCtx) {
    return 0;
}

EXPORT(int, sceNpLookupInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupNpId) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupNpIdAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupPollAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupSetTimeout) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupTerm) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupUserProfile) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupUserProfileAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpLookupWaitAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterAbortRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterCensorComment) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterCensorCommentAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterCreateRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterCreateTitleCtx) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterDeleteRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterDeleteTitleCtx) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterPollAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterSanitizeComment) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterSanitizeCommentAsync) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterSetTimeout) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterTerm) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWordFilterWaitAsync) {
    return UNIMPLEMENTED();
}

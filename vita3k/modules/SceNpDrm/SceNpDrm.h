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

#include <module/module.h>

struct NpDrmGetRifInfoOpt {
    Ptr<char> content_id;
    Ptr<SceUInt64> account_id;
    Ptr<SceInt32> license_version;
    Ptr<SceInt32> drm_type;
    Ptr<SceInt32> flags;
    Ptr<SceUInt32> sku_flags;
    Ptr<SceUInt64> start_time;
    Ptr<SceUInt64> expiration_time;
    Ptr<SceUInt64> extended_flags;
};

static_assert(sizeof(NpDrmGetRifInfoOpt) == 36);

DECL_EXPORT(int, _sceNpDrmGetRifInfo, Ptr<const void> license_address, SceUInt32 license_size,
    SceInt32 check_sign, Ptr<const NpDrmGetRifInfoOpt> user_args);

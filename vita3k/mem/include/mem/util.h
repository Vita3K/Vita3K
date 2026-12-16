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

#include <cstdint>
#include <functional>

using Address = uint32_t;
// Return false for an unrelated fault to keep the protection where the retry permits it.
using ProtectCallback = std::function<bool(Address, bool)>;
// Called after the page was unprotected and without any lock of the memory state held, so it may wait
// for other threads that access the protected memory. The access that triggered it is retried afterwards.
using ProtectResolveCallback = std::function<void(Address, bool)>;

// Powers of 10
constexpr size_t KB(size_t kb) {
    return kb * 1000;
}

constexpr size_t MB(size_t mb) {
    return mb * KB(1000);
}

constexpr size_t GB(size_t gb) {
    return gb * MB(1000);
}

// Powers of 2
constexpr size_t KiB(size_t kib) {
    return kib * 1024;
}

constexpr size_t MiB(size_t mib) {
    return mib * KiB(1024);
}

constexpr size_t GiB(size_t gib) {
    return gib * MiB(1024);
}

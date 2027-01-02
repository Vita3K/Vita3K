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

#include "SceSblPostSsMgrForDriver.h"

#include <io/io.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/tracy.h>

#include <openssl/crypto.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <cstdint>

TRACY_MODULE_NAME(SceSblPostSsMgrForDriver);

EXPORT(SceUInt8, SceSblPostSsMgrForDriver_9D2E2D39) {
    TRACY_FUNC(SceSblPostSsMgrForDriver_9D2E2D39);
    // The store flag is not modeled; normal emulation leaves it clear.
    return 0;
}

constexpr SceSize keystone_size = 0x60;
constexpr SceSize passcode_size = 0x20;
constexpr std::array<SceUInt8, 8> keystone_magic{ 'k', 'e', 'y', 's', 't', 'o', 'n', 'e' };
constexpr std::array<SceUInt8, 32> zero_key{};
constexpr std::array<std::array<SceUInt8, 32>, 2> keystone_hmac_keys{ {
    zero_key,
    { 0x31, 0x0C, 0x2F, 0x2D, 0x70, 0xA6, 0x22, 0x26, 0xF4, 0x58, 0x2B, 0x4F, 0xF0, 0x3E, 0x24, 0x19,
        0x6E, 0xEF, 0x01, 0xEF, 0x73, 0xA8, 0x98, 0x1F, 0x25, 0x04, 0xBD, 0x50, 0x54, 0x9A, 0x47, 0x8F },
} };
constexpr std::array<std::array<SceUInt8, 32>, 2> passcode_hmac_keys{ {
    zero_key,
    { 0x54, 0x3E, 0x36, 0x8D, 0xF6, 0x62, 0x9D, 0x68, 0x2C, 0xD5, 0xA4, 0x36, 0x44, 0xB1, 0xB2, 0xD7,
        0x33, 0xF0, 0xF2, 0x96, 0x4D, 0xCD, 0x2C, 0xE8, 0xE9, 0xCB, 0x95, 0xD7, 0x6C, 0x9D, 0xD9, 0x28 },
} };

static SceUInt16 read_u16_le(const SceUInt8 *data) {
    return static_cast<SceUInt16>(data[0] | (static_cast<SceUInt16>(data[1]) << 8));
}

static bool hmac_matches(const std::array<SceUInt8, 32> &key, const SceUInt8 *data, size_t size, const SceUInt8 *expected) {
    std::array<SceUInt8, 32> digest{};
    unsigned int digest_size = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data, size, digest.data(), &digest_size)
        || digest_size != digest.size())
        return false;
    return CRYPTO_memcmp(digest.data(), expected, digest.size()) == 0;
}

EXPORT(int, SceSblPostSsMgrForDriver_F86F1452, Ptr<const SceUInt8> keystone, Ptr<const SceUInt8> passcode) {
    TRACY_FUNC(SceSblPostSsMgrForDriver_F86F1452, keystone.address(), passcode.address());
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!keystone || !passcode)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, keystone.address(), keystone_size)
        || !is_valid_addr_len(mem, passcode.address(), passcode_size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::array<SceUInt8, keystone_size> record{};
    std::array<SceUInt8, passcode_size> passcode_data{};
    if (!read_guest_memory(mem, keystone.address(), record.data(), record.size())
        || !read_guest_memory(mem, passcode.address(), passcode_data.data(), passcode_data.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (!std::equal(keystone_magic.begin(), keystone_magic.end(), record.begin())
        || read_u16_le(record.data() + 8) != 2)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    const SceUInt16 type = read_u16_le(record.data() + 10);
    if (type >= keystone_hmac_keys.size())
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!hmac_matches(keystone_hmac_keys[type], record.data(), 0x40, record.data() + 0x40)
        || !hmac_matches(passcode_hmac_keys[type], passcode_data.data(), passcode_data.size(), record.data() + 0x20))
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

    return SCE_KERNEL_OK;
}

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

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <module/module.h>
#include <packages/authmgr.h>
#include <util/tracy.h>

#include <openssl/crypto.h>

#include <array>

TRACY_MODULE_NAME(SceSblAuthMgrForDriver);

namespace {
constexpr SceInt32 authmgr_error_invalid_value = static_cast<SceInt32>(0x800F0516u);
constexpr SceInt32 sbl_error_invalid_addr = static_cast<SceInt32>(0x800F0022u);
constexpr SceInt32 sbl_error_crypto = static_cast<SceInt32>(0x800F0028u);
constexpr size_t max_ekc_size = 0x100;
constexpr size_t max_bind_data_size = 0x1000;
constexpr size_t ekc_key_count = 3;

template <size_t Size>
struct SensitiveBuffer {
    std::array<uint8_t, Size> bytes{};
    ~SensitiveBuffer() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

} // namespace

EXPORT(int, SceSblAuthMgrForDriver_41DAEA12, Ptr<void> input, SceSize input_size, Ptr<const void> output, SceSize output_size, int flags) {
    TRACY_FUNC(SceSblAuthMgrForDriver_41DAEA12, input, input_size, output, output_size, flags);

    if (!input || !output || flags != 0 || !input_size || input_size > max_bind_data_size || (input_size & 0x0F)
        || !output_size || output_size > max_bind_data_size || (output_size & 0x0F)
        || (input.address() & 0x3F) || (output.address() & 0x3F))
        return RET_ERROR(authmgr_error_invalid_value);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, input.address(), input_size) || !is_valid_addr_len(mem, output.address(), output_size))
        return RET_ERROR(sbl_error_invalid_addr);

    SensitiveBuffer<max_bind_data_size + 16> encrypted{};
    SensitiveBuffer<max_bind_data_size> seed{};
    if (!read_guest_memory(mem, input.address(), encrypted.bytes.data(), input_size)
        || !read_guest_memory(mem, output.address(), seed.bytes.data(), output_size))
        return RET_ERROR(sbl_error_invalid_addr);

    if (!authmgr::decrypt_bind_data(
            std::span<uint8_t>(encrypted.bytes.data(), input_size), std::span<const uint8_t>(seed.bytes.data(), output_size)))
        return RET_ERROR(sbl_error_crypto);

    if (!write_guest_memory(mem, input.address(), encrypted.bytes.data(), input_size))
        return RET_ERROR(sbl_error_invalid_addr);
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblAuthMgrGetEKc, Ptr<void> buffer, SceSize size, SceUInt32 key_index) {
    TRACY_FUNC(sceSblAuthMgrGetEKc, buffer, size, key_index);

    if (!buffer || !size || size > max_ekc_size || (size & 0x0F) || key_index >= ekc_key_count)
        return RET_ERROR(authmgr_error_invalid_value);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, buffer.address(), size))
        return RET_ERROR(sbl_error_invalid_addr);

    SensitiveBuffer<max_ekc_size + 16> encrypted{};
    if (!read_guest_memory(mem, buffer.address(), encrypted.bytes.data(), size))
        return RET_ERROR(sbl_error_invalid_addr);
    if (!authmgr::decrypt_ekc(std::span<uint8_t>(encrypted.bytes.data(), size), key_index))
        return RET_ERROR(sbl_error_crypto);
    if (!write_guest_memory(mem, buffer.address(), encrypted.bytes.data(), size))
        return RET_ERROR(sbl_error_invalid_addr);
    return SCE_KERNEL_OK;
}

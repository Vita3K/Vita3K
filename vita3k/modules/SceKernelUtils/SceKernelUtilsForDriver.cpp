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

#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <util/log.h>
#include <util/tracy.h>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <memory>

TRACY_MODULE_NAME(SceKernelUtilsForDriver);

EXPORT(int, sceSha1Digest, Ptr<const void> plain, SceSize len, Ptr<void> digest) {
    TRACY_FUNC(sceSha1Digest, plain, len, digest);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    if ((len && !plain.valid(mem)) || !digest.valid(mem))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context) {
        LOG_ERROR("sceSha1Digest: failed to allocate digest context");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (EVP_DigestInit_ex(context.get(), EVP_sha1(), nullptr) != 1) {
        LOG_ERROR("sceSha1Digest: failed to initialize SHA-1");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::array<uint8_t, 4096> buffer{};
    for (SceSize offset = 0; offset < len;) {
        const SceSize chunk_size = std::min<SceSize>(len - offset, static_cast<SceSize>(buffer.size()));
        if (!read_guest_memory(mem, plain.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("sceSha1Digest: invalid input range at {} of size {}", log_hex(plain.address() + offset), log_hex(chunk_size));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (EVP_DigestUpdate(context.get(), buffer.data(), chunk_size) != 1) {
            LOG_ERROR("sceSha1Digest: failed to update SHA-1");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        offset += chunk_size;
    }

    std::array<uint8_t, 20> result{};
    unsigned int result_size = 0;
    if (EVP_DigestFinal_ex(context.get(), result.data(), &result_size) != 1 || result_size != result.size()) {
        LOG_ERROR("sceSha1Digest: failed to finalize SHA-1");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!write_guest_memory(mem, digest.address(), result.data(), static_cast<uint32_t>(result.size()))) {
        LOG_ERROR("sceSha1Digest: invalid output range at {}", log_hex(digest.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    return SCE_KERNEL_OK;
}

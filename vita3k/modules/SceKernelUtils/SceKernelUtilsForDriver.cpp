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
#include <spdlog/fmt/bin_to_hex.h>
#include <util/log.h>
#include <util/tracy.h>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

TRACY_MODULE_NAME(SceKernelUtilsForDriver);

struct SceAesCompactContext {
    uint32_t size;
    uint32_t key_words;
    uint32_t block_words;
    uint32_t rounds;
    std::array<uint32_t, 120> round_keys;
};

static_assert(sizeof(SceAesCompactContext) == 0x1F0);

struct AesContextBuffer {
    SceAesCompactContext value{};
    ~AesContextBuffer() {
        OPENSSL_cleanse(&value, sizeof(value));
    }
};

struct AesKeyBuffer {
    std::array<uint8_t, 32> value{};
    ~AesKeyBuffer() {
        OPENSSL_cleanse(value.data(), value.size());
    }
};

static uint8_t aes_gf_multiply(uint8_t lhs, uint8_t rhs) {
    uint8_t result = 0;
    for (unsigned int bit = 0; bit < 8; ++bit) {
        if (rhs & 1)
            result ^= lhs;
        lhs = static_cast<uint8_t>((lhs << 1) ^ ((lhs & 0x80) ? 0x1B : 0));
        rhs >>= 1;
    }
    return result;
}

static uint8_t aes_sub_byte(uint8_t value) {
    uint8_t inverse = 0;
    if (value) {
        uint8_t base = value;
        unsigned int exponent = 254;
        inverse = 1;
        while (exponent) {
            if (exponent & 1)
                inverse = aes_gf_multiply(inverse, base);
            base = aes_gf_multiply(base, base);
            exponent >>= 1;
        }
    }
    const auto rotate = [](uint8_t byte, unsigned int amount) {
        return static_cast<uint8_t>((byte << amount) | (byte >> (8 - amount)));
    };
    return static_cast<uint8_t>(inverse ^ rotate(inverse, 1) ^ rotate(inverse, 2)
        ^ rotate(inverse, 3) ^ rotate(inverse, 4) ^ 0x63);
}

static const EVP_CIPHER *aes_ecb_cipher(uint32_t key_size_bits) {
    switch (key_size_bits) {
    case 128:
        return EVP_aes_128_ecb();
    case 192:
        return EVP_aes_192_ecb();
    case 256:
        return EVP_aes_256_ecb();
    default:
        return nullptr;
    }
}

static bool initialize_aes_compact_context(SceAesCompactContext &context, const uint8_t *key, uint32_t key_size_bits) {
    if (key_size_bits != 128 && key_size_bits != 192 && key_size_bits != 256)
        return false;

    context = {};
    context.size = sizeof(context);
    context.key_words = key_size_bits / 32;
    context.block_words = 4;
    context.rounds = std::max(context.key_words, context.block_words) + 6;
    auto *schedule = reinterpret_cast<uint8_t *>(context.round_keys.data());
    const uint32_t total_words = context.block_words * (context.rounds + 1);
    std::memcpy(schedule, key, key_size_bits / 8);

    uint8_t round_constant = 1;
    for (uint32_t word = context.key_words; word < total_words; ++word) {
        std::array<uint8_t, 4> temporary{};
        std::memcpy(temporary.data(), schedule + (word - 1) * temporary.size(), temporary.size());
        if (word % context.key_words == 0) {
            std::rotate(temporary.begin(), temporary.begin() + 1, temporary.end());
            for (auto &byte : temporary)
                byte = aes_sub_byte(byte);
            temporary[0] ^= round_constant;
            round_constant = static_cast<uint8_t>((round_constant << 1) ^ ((round_constant & 0x80) ? 0x1B : 0));
        } else if (context.key_words > 6 && word % context.key_words == 4) {
            for (auto &byte : temporary)
                byte = aes_sub_byte(byte);
        }
        for (size_t byte = 0; byte < temporary.size(); ++byte)
            schedule[word * temporary.size() + byte] = schedule[(word - context.key_words) * temporary.size() + byte] ^ temporary[byte];
    }
    return true;
}

EXPORT(int, sceSha1Digest, Ptr<const void> plain, SceSize len, Ptr<void> digest) {
    TRACY_FUNC(sceSha1Digest, plain, len, digest);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (len == 0x100) {
        LOG_DEBUG("sceSha1Digest: call input={} len={} output={} caller_pc={} caller_lr={}",
            log_hex(plain.address()), log_hex(len), log_hex(digest.address()), log_hex(thread->cpu->get_pc()),
            log_hex(thread->cpu->get_lr()));
    }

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

    LOG_INFO("sceSha1Digest: input={} len={} output={} result={}", log_hex(plain.address()), log_hex(len),
        log_hex(digest.address()), spdlog::to_hex(result));
    return SCE_KERNEL_OK;
}

EXPORT(int, SceKernelUtilsForDriver_302947B6, Ptr<const void> context_ptr, Ptr<const void> input_ptr, Ptr<void> output_ptr) {
    TRACY_FUNC(SceKernelUtilsForDriver_302947B6, context_ptr, input_ptr, output_ptr);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    AesContextBuffer context;
    std::array<uint8_t, 16> input{};
    std::array<uint8_t, 32> output{};
    if (!read_guest_memory(mem, context_ptr.address(), &context.value, sizeof(context.value))
        || !read_guest_memory(mem, input_ptr.address(), input.data(), static_cast<uint32_t>(input.size()))) {
        LOG_ERROR("SceKernelUtilsForDriver_302947B6: invalid context or input range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    if (context.value.size != sizeof(context.value) || context.value.block_words != 4
        || (context.value.key_words != 4 && context.value.key_words != 6 && context.value.key_words != 8)
        || context.value.rounds != std::max(context.value.key_words, context.value.block_words) + 6) {
        LOG_ERROR("SceKernelUtilsForDriver_302947B6: invalid compact AES context");
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    }

    const uint32_t key_size_bits = context.value.key_words * 32;
    const auto *cipher = aes_ecb_cipher(key_size_bits);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> cipher_context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    const auto *key = reinterpret_cast<const uint8_t *>(context.value.round_keys.data());
    int output_size = 0;
    int final_size = 0;
    if (!cipher || !cipher_context || EVP_EncryptInit_ex(cipher_context.get(), cipher, nullptr, key, nullptr) != 1
        || EVP_CIPHER_CTX_set_padding(cipher_context.get(), 0) != 1
        || EVP_EncryptUpdate(cipher_context.get(), output.data(), &output_size, input.data(), static_cast<int>(input.size())) != 1
        || EVP_EncryptFinal_ex(cipher_context.get(), output.data() + output_size, &final_size) != 1
        || output_size + final_size != static_cast<int>(input.size())) {
        LOG_ERROR("SceKernelUtilsForDriver_302947B6: AES block encryption failed");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!write_guest_memory(mem, output_ptr.address(), output.data(), static_cast<uint32_t>(input.size()))) {
        LOG_ERROR("SceKernelUtilsForDriver_302947B6: invalid output range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    LOG_DEBUG("SceKernelUtilsForDriver_302947B6: encrypted one block context={} input={} output={}",
        log_hex(context_ptr.address()), log_hex(input_ptr.address()), log_hex(output_ptr.address()));
    return SCE_KERNEL_OK;
}

EXPORT(int, SceKernelUtilsForDriver_EDA97D6D, Ptr<void> context_ptr, SceSize block_size_bits, SceSize key_size_bits, Ptr<const void> key_ptr) {
    TRACY_FUNC(SceKernelUtilsForDriver_EDA97D6D, context_ptr, block_size_bits, key_size_bits, key_ptr);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (block_size_bits != 128 || !aes_ecb_cipher(key_size_bits))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    MemState &mem = thread->cpu->mem;
    AesKeyBuffer key;
    const auto key_size = static_cast<uint32_t>(key_size_bits / 8);
    if (!read_guest_memory(mem, key_ptr.address(), key.value.data(), key_size)) {
        LOG_ERROR("SceKernelUtilsForDriver_EDA97D6D: invalid key range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    AesContextBuffer context;
    if (!initialize_aes_compact_context(context.value, key.value.data(), static_cast<uint32_t>(key_size_bits)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    if (!write_guest_memory(mem, context_ptr.address(), &context.value, sizeof(context.value))) {
        LOG_ERROR("SceKernelUtilsForDriver_EDA97D6D: invalid context range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    LOG_DEBUG("SceKernelUtilsForDriver_EDA97D6D: initialized compact AES context={} block_bits={} key_bits={}",
        log_hex(context_ptr.address()), log_hex(block_size_bits), log_hex(key_size_bits));
    return SCE_KERNEL_OK;
}

EXPORT(int, sceSha256Digest, Ptr<const void> plain, SceSize len, Ptr<void> digest) {
    TRACY_FUNC(sceSha256Digest, plain, len, digest);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    if ((len && !plain.valid(mem)) || !digest.valid(mem))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context) {
        LOG_ERROR("sceSha256Digest: failed to allocate digest context");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        LOG_ERROR("sceSha256Digest: failed to initialize SHA-256");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::array<uint8_t, 4096> buffer{};
    for (SceSize offset = 0; offset < len;) {
        const SceSize chunk_size = std::min<SceSize>(len - offset, static_cast<SceSize>(buffer.size()));
        if (!read_guest_memory(mem, plain.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("sceSha256Digest: invalid input range at {} of size {}", log_hex(plain.address() + offset), log_hex(chunk_size));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (EVP_DigestUpdate(context.get(), buffer.data(), chunk_size) != 1) {
            LOG_ERROR("sceSha256Digest: failed to update SHA-256");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        offset += chunk_size;
    }

    std::array<uint8_t, 32> result{};
    unsigned int result_size = 0;
    if (EVP_DigestFinal_ex(context.get(), result.data(), &result_size) != 1 || result_size != result.size()) {
        LOG_ERROR("sceSha256Digest: failed to finalize SHA-256");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!write_guest_memory(mem, digest.address(), result.data(), static_cast<uint32_t>(result.size()))) {
        LOG_ERROR("sceSha256Digest: invalid output range at {}", log_hex(digest.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, sceHmacSha256Digest, Ptr<const void> key, SceSize key_len, Ptr<const void> plain, SceSize len, Ptr<void> digest) {
    TRACY_FUNC(sceHmacSha256Digest, key, key_len, plain, len, digest);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    if ((key_len && !key.valid(mem)) || (len && !plain.valid(mem)) || !digest.valid(mem))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    struct HmacKeyBuffer {
        std::vector<uint8_t> bytes;
        ~HmacKeyBuffer() {
            if (!bytes.empty())
                OPENSSL_cleanse(bytes.data(), bytes.size());
        }
    } key_buffer;
    try {
        key_buffer.bytes.resize(key_len);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceHmacSha256Digest: failed to allocate key buffer");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (key_len && !read_guest_memory(mem, key.address(), key_buffer.bytes.data(), key_len)) {
        LOG_ERROR("sceHmacSha256Digest: invalid key range at {} of size {}", log_hex(key.address()), log_hex(key_len));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    using Mac = std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)>;
    using MacContext = std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)>;
    Mac mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr), EVP_MAC_free);
    MacContext context(mac ? EVP_MAC_CTX_new(mac.get()) : nullptr, EVP_MAC_CTX_free);
    if (!mac || !context) {
        LOG_ERROR("sceHmacSha256Digest: failed to initialize HMAC context");
        return RET_ERROR(mac ? SCE_KERNEL_ERROR_NO_MEMORY : SCE_KERNEL_ERROR_ERROR);
    }

    char digest_name[] = "SHA256";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
        OSSL_PARAM_construct_end()
    };
    const uint8_t empty_key = 0;
    const uint8_t *key_data = key_len ? key_buffer.bytes.data() : &empty_key;
    if (EVP_MAC_init(context.get(), key_data, key_len, params) != 1) {
        LOG_ERROR("sceHmacSha256Digest: failed to initialize SHA-256 HMAC");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::array<uint8_t, 4096> buffer{};
    for (SceSize offset = 0; offset < len;) {
        const SceSize chunk_size = std::min<SceSize>(len - offset, static_cast<SceSize>(buffer.size()));
        if (!read_guest_memory(mem, plain.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("sceHmacSha256Digest: invalid input range at {} of size {}", log_hex(plain.address() + offset), log_hex(chunk_size));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (EVP_MAC_update(context.get(), buffer.data(), chunk_size) != 1) {
            LOG_ERROR("sceHmacSha256Digest: failed to update SHA-256 HMAC");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        offset += chunk_size;
    }

    std::array<uint8_t, 32> result{};
    size_t result_size = 0;
    if (EVP_MAC_final(context.get(), result.data(), &result_size, result.size()) != 1 || result_size != result.size()) {
        LOG_ERROR("sceHmacSha256Digest: failed to finalize SHA-256 HMAC");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!write_guest_memory(mem, digest.address(), result.data(), static_cast<uint32_t>(result.size()))) {
        LOG_ERROR("sceHmacSha256Digest: invalid output range at {}", log_hex(digest.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, sceHmacSha1Digest, Ptr<const void> key, SceSize key_len, Ptr<const void> plain, SceSize len, Ptr<void> digest) {
    TRACY_FUNC(sceHmacSha1Digest, key, key_len, plain, len, digest);

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = thread->cpu->mem;
    if ((key_len && !key.valid(mem)) || (len && !plain.valid(mem)) || !digest.valid(mem))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    struct HmacKeyBuffer {
        std::vector<uint8_t> bytes;
        ~HmacKeyBuffer() {
            if (!bytes.empty())
                OPENSSL_cleanse(bytes.data(), bytes.size());
        }
    } key_buffer;
    try {
        key_buffer.bytes.resize(key_len);
    } catch (const std::bad_alloc &) {
        LOG_ERROR("sceHmacSha1Digest: failed to allocate key buffer");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    if (key_len && !read_guest_memory(mem, key.address(), key_buffer.bytes.data(), key_len)) {
        LOG_ERROR("sceHmacSha1Digest: invalid key range at {} of size {}", log_hex(key.address()), log_hex(key_len));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    using Mac = std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)>;
    using MacContext = std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)>;
    Mac mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr), EVP_MAC_free);
    MacContext context(mac ? EVP_MAC_CTX_new(mac.get()) : nullptr, EVP_MAC_CTX_free);
    if (!mac || !context) {
        LOG_ERROR("sceHmacSha1Digest: failed to initialize HMAC context");
        return RET_ERROR(mac ? SCE_KERNEL_ERROR_NO_MEMORY : SCE_KERNEL_ERROR_ERROR);
    }

    char digest_name[] = "SHA1";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
        OSSL_PARAM_construct_end()
    };
    const uint8_t empty_key = 0;
    const uint8_t *key_data = key_len ? key_buffer.bytes.data() : &empty_key;
    if (EVP_MAC_init(context.get(), key_data, key_len, params) != 1) {
        LOG_ERROR("sceHmacSha1Digest: failed to initialize SHA-1 HMAC");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::array<uint8_t, 4096> buffer{};
    for (SceSize offset = 0; offset < len;) {
        const SceSize chunk_size = std::min<SceSize>(len - offset, static_cast<SceSize>(buffer.size()));
        if (!read_guest_memory(mem, plain.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("sceHmacSha1Digest: invalid input range at {} of size {}", log_hex(plain.address() + offset), log_hex(chunk_size));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (EVP_MAC_update(context.get(), buffer.data(), chunk_size) != 1) {
            LOG_ERROR("sceHmacSha1Digest: failed to update SHA-1 HMAC");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        offset += chunk_size;
    }

    std::array<uint8_t, 20> result{};
    size_t result_size = 0;
    if (EVP_MAC_final(context.get(), result.data(), &result_size, result.size()) != 1 || result_size != result.size()) {
        LOG_ERROR("sceHmacSha1Digest: failed to finalize SHA-1 HMAC");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    if (!write_guest_memory(mem, digest.address(), result.data(), static_cast<uint32_t>(result.size()))) {
        LOG_ERROR("sceHmacSha1Digest: invalid output range at {}", log_hex(digest.address()));
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    LOG_DEBUG("sceHmacSha1Digest: key_len={} input={} len={} output={}", log_hex(key_len), log_hex(plain.address()),
        log_hex(len), log_hex(digest.address()));
    return SCE_KERNEL_OK;
}

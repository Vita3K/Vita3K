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

#include "SceSblSsMgrForDriver.h"
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/tracy.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>

TRACY_MODULE_NAME(SceSblSsMgrForDriver);

struct NvsArea {
    SceUInt32 offset;
    SceSize size;
};

constexpr std::array<NvsArea, 6> nvs_areas{ {
    { 0x4A4, 0x04 },
    { 0x500, 0x01 },
    { 0x482, 0x01 },
    { 0x4E0, 0x20 },
    { 0x483, 0x01 },
    { 0x486, 0x01 },
} };
constexpr SceSize nvs_storage_size = 0x501;
constexpr SceInt32 sbl_error_invalid_argument = static_cast<SceInt32>(0x800F0016u);
constexpr SceInt32 dmac5_error_invalid_argument = static_cast<SceInt32>(0x800F1516u);

struct AesKeyBuffer {
    std::array<uint8_t, 32> value{};
    ~AesKeyBuffer() {
        OPENSSL_cleanse(value.data(), value.size());
    }
};

struct AesInputBuffer {
    std::array<uint8_t, 4096> value{};
};

const EVP_CIPHER *aes_ctr_cipher(int key_bits) {
    switch (key_bits) {
    case 128:
        return EVP_aes_128_ctr();
    case 192:
        return EVP_aes_192_ctr();
    case 256:
        return EVP_aes_256_ctr();
    default:
        return nullptr;
    }
}

std::mutex nvs_mutex;
std::array<uint8_t, nvs_storage_size> nvs_storage{};

struct Dmac5HashContextKey {
    SceUID process_id;
    uint32_t context_address;
    uint32_t hash_mode;

    bool operator==(const Dmac5HashContextKey &) const = default;
};

struct Dmac5HashContextKeyHash {
    size_t operator()(const Dmac5HashContextKey &key) const {
        const auto process_hash = std::hash<SceUID>{}(key.process_id);
        const auto context_hash = std::hash<uint32_t>{}(key.context_address);
        const auto mode_hash = std::hash<uint32_t>{}(key.hash_mode);
        return process_hash ^ (context_hash << 1) ^ (mode_hash << 2);
    }
};

struct Dmac5HashState {
    MD5_CTX context{};
};

using Dmac5HashContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

struct Dmac5HashTransformContext {
    std::array<SceUInt32, 8> state{};
    SceUInt64 length{};
};

static_assert(sizeof(Dmac5HashTransformContext) == 0x28);

std::mutex dmac5_hash_mutex;
std::unordered_map<Dmac5HashContextKey, Dmac5HashState, Dmac5HashContextKeyHash> dmac5_hash_states;

const EVP_MD *dmac5_hash_digest(SceUInt32 command) {
    const auto effective_command = command | 3;
    if ((effective_command & 7) != 3)
        return nullptr;

    const auto mode = effective_command & 0x38;
    if (mode == 0x38)
        return EVP_md5();
    if ((mode & 0x18) == 0)
        return EVP_sha1();
    if ((mode & 0x18) == 0x10)
        return EVP_sha256();
    return nullptr;
}

uint32_t dmac5_byte_swap32(uint32_t value) {
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8)
        | ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

template <typename Context, typename Update>
int update_dmac5_hash_chunks(Context *context, MemState &mem, uint32_t source, SceSize size, Update update, const char *export_name) {
    std::array<uint8_t, 4096> input{};
    for (SceSize offset = 0; offset < size;) {
        const auto chunk_size = std::min<SceSize>(size - offset, static_cast<SceSize>(input.size()));
        if (!read_guest_memory(mem, source + static_cast<uint32_t>(offset), input.data(), static_cast<uint32_t>(chunk_size))) {
            LOG_ERROR("{}: invalid input range at {}", export_name, log_hex(source + static_cast<uint32_t>(offset)));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (update(context, input.data(), static_cast<size_t>(chunk_size)) != 1) {
            LOG_ERROR("{}: hash update failed", export_name);
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        offset += chunk_size;
    }
    return SCE_KERNEL_OK;
}

int update_dmac5_hash(EVP_MD_CTX *context, MemState &mem, uint32_t source, SceSize size, const char *export_name) {
    return update_dmac5_hash_chunks(context, mem, source, size, [](EVP_MD_CTX *ctx, const uint8_t *input, size_t input_size) { return EVP_DigestUpdate(ctx, input, input_size); }, export_name);
}

bool valid_nvs_size(SceSize size) {
    return size == 1 || size == 2 || size == 4 || size == 8 || size == 0x10 || size == 0x20;
}

const NvsArea *get_nvs_area(SceUInt32 area, Ptr<const void> buffer, SceSize size) {
    if (area >= nvs_areas.size() || !buffer || !valid_nvs_size(size))
        return nullptr;

    const NvsArea &nvs_area = nvs_areas[area];
    return size >= nvs_area.size ? &nvs_area : nullptr;
}

const NvsArea *get_nvs_area(SceUInt32 area, Ptr<void> buffer, SceSize size) {
    return get_nvs_area(area, Ptr<const void>(buffer), size);
}

EXPORT(int, sceSblSsSetNvsData, SceUInt32 area, Ptr<const void> buffer, SceSize size) {
    TRACY_FUNC(sceSblSsSetNvsData, area, buffer, size);
    const NvsArea *nvs_area = get_nvs_area(area, buffer, size);
    if (!nvs_area)
        return RET_ERROR(sbl_error_invalid_argument);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    std::array<uint8_t, 0x20> value{};
    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, buffer.address(), nvs_area->size) || !read_guest_memory(mem, buffer.address(), value.data(), nvs_area->size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    const std::lock_guard lock(nvs_mutex);
    std::copy_n(value.begin(), nvs_area->size, nvs_storage.begin() + nvs_area->offset);
    return SCE_KERNEL_OK;
}

EXPORT(int, SceSblSsMgrForDriver_82B5DCEF, Ptr<const void> src, Ptr<void> dst, int size, Ptr<const void> key, int key_bits, Ptr<void> iv, int coherent) {
    TRACY_FUNC(SceSblSsMgrForDriver_82B5DCEF, src, dst, size, key, key_bits, iv, coherent);

    if (size < 0 || !aes_ctr_cipher(key_bits))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    AesKeyBuffer key_buffer;
    std::array<uint8_t, 16> counter{};
    const auto key_size = static_cast<uint32_t>(key_bits / 8);
    if (!is_valid_addr_len(mem, key.address(), key_size) || !is_valid_addr_len(mem, iv.address(), static_cast<uint32_t>(counter.size()))
        || (size && (!is_valid_addr_len(mem, src.address(), static_cast<uint32_t>(size)) || !is_valid_addr_len(mem, dst.address(), static_cast<uint32_t>(size))))) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: invalid guest buffer range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    if (!read_guest_memory(mem, key.address(), key_buffer.value.data(), key_size)
        || !read_guest_memory(mem, iv.address(), counter.data(), static_cast<uint32_t>(counter.size()))) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: failed to read key or counter");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    const auto input_counter = counter;
    // DMAC5 uses a byte-reversed counter representation compared with EVP's CTR mode.
    std::reverse(counter.begin(), counter.end());

    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: failed to allocate AES context");
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    }
    const auto *cipher = aes_ctr_cipher(key_bits);
    if (EVP_EncryptInit_ex(context.get(), cipher, nullptr, key_buffer.value.data(), counter.data()) != 1) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: failed to initialize AES-CTR");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    AesInputBuffer input{};
    std::array<uint8_t, 4096> output{};
    for (uint32_t offset = 0; offset < static_cast<uint32_t>(size);) {
        const auto chunk_size = std::min<uint32_t>(static_cast<uint32_t>(size) - offset, static_cast<uint32_t>(input.value.size()));
        if (!read_guest_memory(mem, src.address() + offset, input.value.data(), chunk_size)) {
            LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: invalid input at {}", log_hex(src.address() + offset));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }

        int output_size = 0;
        if (EVP_EncryptUpdate(context.get(), output.data(), &output_size, input.value.data(), static_cast<int>(chunk_size)) != 1
            || output_size != static_cast<int>(chunk_size)) {
            LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: AES-CTR encryption failed");
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
        if (!write_guest_memory(mem, dst.address() + offset, output.data(), chunk_size)) {
            LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: invalid output at {}", log_hex(dst.address() + offset));
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        offset += chunk_size;
    }

    std::array<uint8_t, EVP_MAX_BLOCK_LENGTH> final_output{};
    int final_size = 0;
    if (EVP_EncryptFinal_ex(context.get(), final_output.data(), &final_size) != 1 || final_size != 0) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: AES-CTR finalization failed");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    const uint32_t block_count = static_cast<uint32_t>(size) / 16 + (size % 16 != 0);
    for (uint32_t block = 0; block < block_count; ++block) {
        for (size_t byte = counter.size(); byte > 0; --byte) {
            if (++counter[byte - 1] != 0)
                break;
        }
    }
    std::reverse(counter.begin(), counter.end());
    if (!write_guest_memory(mem, iv.address(), counter.data(), static_cast<uint32_t>(counter.size()))) {
        LOG_ERROR("SceSblSsMgrForDriver_82B5DCEF: failed to update counter");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }
    return SCE_KERNEL_OK;
}

EXPORT(int, SceSblSsMgrForDriver_9641374E, Ptr<const void> src, Ptr<void> dst, SceSize size, Ptr<void> iv, int coherent, SceUInt32 command, SceUInt32 flags) {
    TRACY_FUNC(SceSblSsMgrForDriver_9641374E, src, dst, size, iv, coherent, command, flags);

    const EVP_MD *digest = dmac5_hash_digest(command);
    const bool is_md5 = (command & 0x38) == 0x38;
    const bool uses_context = flags != 0;
    const bool aligned_destination = dst && (dst.address() & 0x1Fu) == 0;
    const bool returns_digest = aligned_destination || (flags & ~0x800u) == 0;
    const bool valid_flags = flags == 0 || flags == 0x400 || flags == 0x800 || flags == 0xC00;
    if (!src || !size || !digest || !valid_flags || (returns_digest && !dst) || (uses_context && !iv)) {
        LOG_ERROR("{} invalid DMAC5 arguments src={} dst={} size={} iv={} coherent={} command={} flags={} digest_supported={} flags_supported={}",
            export_name, log_hex(src.address()), log_hex(dst.address()), log_hex(size), log_hex(iv.address()), coherent,
            log_hex(command), log_hex(flags), digest != nullptr, valid_flags);
        return RET_ERROR(dmac5_error_invalid_argument);
    }

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    const auto digest_size = static_cast<uint32_t>(EVP_MD_size(digest));
    const auto context_size = is_md5 ? 16u : 40u;
    if (!is_valid_addr_len(mem, src.address(), static_cast<uint32_t>(size))
        || (returns_digest && !is_valid_addr_len(mem, dst.address(), digest_size))
        || (uses_context && !is_valid_addr_len(mem, iv.address(), context_size))) {
        LOG_ERROR("SceSblSsMgrForDriver_9641374E: invalid guest buffer range");
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    std::array<uint8_t, EVP_MAX_MD_SIZE> output{};
    unsigned int output_size = 0;
    if (!uses_context) {
        Dmac5HashContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!context)
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        if (EVP_DigestInit_ex(context.get(), digest, nullptr) != 1)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        const int update_result = update_dmac5_hash(context.get(), mem, src.address(), size, export_name);
        if (update_result != SCE_KERNEL_OK)
            return update_result;
        if (EVP_DigestFinal_ex(context.get(), output.data(), &output_size) != 1 || output_size != digest_size)
            return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        if (!write_guest_memory(mem, dst.address(), output.data(), digest_size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    } else if (is_md5) {
        const auto process_id = emuenv.kernel.get_thread_process_id(caller->id);
        if (!process_id)
            return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

        const Dmac5HashContextKey key{ *process_id, iv.address(), 0x38 };
        const std::lock_guard lock(dmac5_hash_mutex);
        auto state = dmac5_hash_states.find(key);
        Dmac5HashState hash_state{};
        const bool initializes_context = flags == 0x400;
        if (initializes_context) {
            hash_state.context.A = 0x67452301;
            hash_state.context.B = 0xEFCDAB89;
            hash_state.context.C = 0x98BADCFE;
            hash_state.context.D = 0x10325476;
            hash_state.context.Nl = 0;
            hash_state.context.Nh = 0;
            hash_state.context.num = 0;
        } else {
            if (state != dmac5_hash_states.end())
                hash_state = state->second;
            std::array<uint32_t, 4> guest_state{};
            if (!read_guest_memory(mem, iv.address(), guest_state.data(), static_cast<uint32_t>(sizeof(guest_state))))
                return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
            hash_state.context.A = guest_state[0];
            hash_state.context.B = guest_state[1];
            hash_state.context.C = guest_state[2];
            hash_state.context.D = guest_state[3];
        }

        const int update_result = update_dmac5_hash_chunks(&hash_state.context, mem, src.address(), size, [](MD5_CTX *ctx, const uint8_t *input, size_t input_size) { return MD5_Update(ctx, input, input_size); }, export_name);
        if (update_result != SCE_KERNEL_OK) {
            dmac5_hash_states.erase(key);
            return update_result;
        }

        const bool finalizes_context = flags == 0x800;
        if (finalizes_context) {
            if (MD5_Final(output.data(), &hash_state.context) != 1) {
                dmac5_hash_states.erase(key);
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
        } else if (returns_digest) {
            MD5_CTX digest_context = hash_state.context;
            if (MD5_Final(output.data(), &digest_context) != 1) {
                dmac5_hash_states.erase(key);
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
        }
        const std::array<uint32_t, 4> updated_guest_state{
            hash_state.context.A, hash_state.context.B, hash_state.context.C, hash_state.context.D
        };
        if (!write_guest_memory(mem, iv.address(), updated_guest_state.data(), static_cast<uint32_t>(sizeof(updated_guest_state)))
            || (returns_digest && !write_guest_memory(mem, dst.address(), output.data(), digest_size))) {
            dmac5_hash_states.erase(key);
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        if (finalizes_context) {
            dmac5_hash_states.erase(key);
        } else {
            dmac5_hash_states.insert_or_assign(key, std::move(hash_state));
        }
    } else {
        Dmac5HashTransformContext hash_context{};
        if (!read_guest_memory(mem, iv.address(), &hash_context, sizeof(hash_context)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        const bool initializes_context = flags == 0x400;
        if (initializes_context)
            hash_context.length = 0;
        const auto added_bits = static_cast<SceUInt64>(size) * 8;
        if (hash_context.length > std::numeric_limits<SceUInt64>::max() - added_bits)
            return RET_ERROR(dmac5_error_invalid_argument);

        if ((command & 0x18) == 0) {
            SHA_CTX context{};
            if (initializes_context) {
                context.h0 = 0x67452301;
                context.h1 = 0xEFCDAB89;
                context.h2 = 0x98BADCFE;
                context.h3 = 0x10325476;
                context.h4 = 0xC3D2E1F0;
            } else {
                context.h0 = dmac5_byte_swap32(hash_context.state[0]);
                context.h1 = dmac5_byte_swap32(hash_context.state[1]);
                context.h2 = dmac5_byte_swap32(hash_context.state[2]);
                context.h3 = dmac5_byte_swap32(hash_context.state[3]);
                context.h4 = dmac5_byte_swap32(hash_context.state[4]);
            }
            context.Nl = static_cast<uint32_t>(hash_context.length);
            context.Nh = static_cast<uint32_t>(hash_context.length >> 32);
            const int update_result = update_dmac5_hash_chunks(&context, mem, src.address(), size, [](SHA_CTX *ctx, const uint8_t *input, size_t input_size) { return SHA1_Update(ctx, input, input_size); }, export_name);
            if (update_result != SCE_KERNEL_OK)
                return update_result;
            const bool finalizes_context = flags == 0x800;
            if (finalizes_context && SHA1_Final(output.data(), &context) != 1)
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            if (!finalizes_context && returns_digest) {
                SHA_CTX digest_context = context;
                if (SHA1_Final(output.data(), &digest_context) != 1)
                    return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
            hash_context.state = {};
            hash_context.state[0] = dmac5_byte_swap32(context.h0);
            hash_context.state[1] = dmac5_byte_swap32(context.h1);
            hash_context.state[2] = dmac5_byte_swap32(context.h2);
            hash_context.state[3] = dmac5_byte_swap32(context.h3);
            hash_context.state[4] = dmac5_byte_swap32(context.h4);
            hash_context.length = (static_cast<SceUInt64>(context.Nh) << 32) | context.Nl;
        } else {
            SHA256_CTX context{};
            constexpr std::array<uint32_t, 8> initial_state{
                0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
                0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19
            };
            for (size_t i = 0; i < hash_context.state.size(); ++i)
                context.h[i] = initializes_context
                    ? initial_state[i]
                    : dmac5_byte_swap32(hash_context.state[i]);
            context.Nl = static_cast<uint32_t>(hash_context.length);
            context.Nh = static_cast<uint32_t>(hash_context.length >> 32);
            context.md_len = SHA256_DIGEST_LENGTH;
            const int update_result = update_dmac5_hash_chunks(&context, mem, src.address(), size, [](SHA256_CTX *ctx, const uint8_t *input, size_t input_size) { return SHA256_Update(ctx, input, input_size); }, export_name);
            if (update_result != SCE_KERNEL_OK)
                return update_result;
            const bool finalizes_context = flags == 0x800;
            if (finalizes_context && SHA256_Final(output.data(), &context) != 1)
                return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            if (!finalizes_context && returns_digest) {
                SHA256_CTX digest_context = context;
                if (SHA256_Final(output.data(), &digest_context) != 1)
                    return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
            }
            for (size_t i = 0; i < hash_context.state.size(); ++i)
                hash_context.state[i] = dmac5_byte_swap32(context.h[i]);
            hash_context.length = (static_cast<SceUInt64>(context.Nh) << 32) | context.Nl;
        }

        if (!write_guest_memory(mem, iv.address(), &hash_context, sizeof(hash_context)))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        if (returns_digest && !write_guest_memory(mem, dst.address(), output.data(), digest_size))
            return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    }

    return SCE_KERNEL_OK;
}

EXPORT(int, sceSblSsGetNvsData, SceUInt32 area, Ptr<void> buffer, SceSize size) {
    TRACY_FUNC(sceSblSsGetNvsData, area, buffer, size);
    const NvsArea *nvs_area = get_nvs_area(area, buffer, size);
    if (!nvs_area)
        return RET_ERROR(sbl_error_invalid_argument);

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    std::array<uint8_t, 0x20> value{};
    {
        const std::lock_guard lock(nvs_mutex);
        std::copy_n(nvs_storage.begin() + nvs_area->offset, nvs_area->size, value.begin());
    }

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, buffer.address(), nvs_area->size) || !write_guest_memory(mem, buffer.address(), value.data(), nvs_area->size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return SCE_KERNEL_OK;
}

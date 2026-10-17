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

#include <kernel/aimgr.h>

#include <util/log.h>
#include <util/types.h>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/params.h>

#include <algorithm>
#include <memory>

#define REG32(addr) (*(volatile uint32_t *)(addr))

static constexpr uint8_t aimgrTokenAesKey[16] = {
#if FW_DEBUG
    0xeau, 0x35u, 0xfau, 0x34u, 0xb7u, 0x47u, 0x92u, 0x9au,
    0x54u, 0x02u, 0x19u, 0xdbu, 0xa2u, 0xdau, 0x00u, 0x1fu
#else
    0x88u, 0x60u, 0x73u, 0xdeu, 0x05u, 0x11u, 0xf0u, 0x58u,
    0x17u, 0x92u, 0xdcu, 0x66u, 0xfdu, 0x6cu, 0xa6u, 0xafu
#endif
};

/* 0x80c2cc..0x80c2dc: 16-byte encrypted certificate verification key seed */
static constexpr uint8_t aimgrCertKeySeed[16] = {
    0x4eu, 0x50u, 0x70u, 0x70u, 0x82u, 0x1cu, 0x57u, 0x14u,
    0x41u, 0x5eu, 0x98u, 0x04u, 0xd6u, 0xaau, 0xe3u, 0x24u
};

/* 0x80c288..0x80c2c8: 64-byte HMAC-SHA-256 key for token authentication */
static constexpr uint8_t aimgrTokenHmacKey[64] = {
#if FW_DEBUG
    0x12u, 0x7eu, 0x48u, 0x02u, 0x31u, 0x34u, 0x6au, 0x26u,
    0x05u, 0x2fu, 0xfcu, 0xf9u, 0xb5u, 0xf5u, 0x5fu, 0x45u,
    0xe9u, 0xe2u, 0xbfu, 0xaeu, 0x7cu, 0x9bu, 0xafu, 0xb2u,
    0x65u, 0x4du, 0x8eu, 0xfeu, 0x47u, 0x1du, 0x49u, 0x0eu,
    0x71u, 0x74u, 0x2fu, 0x19u, 0xd1u, 0x7cu, 0x3eu, 0x10u,
    0x8fu, 0x52u, 0xe1u, 0xa0u, 0x0eu, 0xf6u, 0xc0u, 0xb9u,
    0x02u, 0x7du, 0x77u, 0x90u, 0x29u, 0x61u, 0x8cu, 0x38u,
    0x9cu, 0xc9u, 0x45u, 0x97u, 0x25u, 0x47u, 0x83u, 0xc8u
#else
    0x4du, 0x3eu, 0x17u, 0x1cu, 0xfbu, 0x60u, 0xdfu, 0x96u,
    0xd1u, 0xafu, 0xa6u, 0xe7u, 0x6fu, 0xebu, 0xfbu, 0x5cu,
    0x07u, 0x9au, 0x5du, 0x17u, 0x79u, 0x19u, 0xc3u, 0xefu,
    0x41u, 0x7bu, 0xafu, 0xa2u, 0x3au, 0x0bu, 0x0du, 0xe2u,
    0x03u, 0x66u, 0x24u, 0xf0u, 0xc8u, 0x7au, 0x8du, 0x36u,
    0x59u, 0xdau, 0xe1u, 0x9eu, 0x77u, 0x19u, 0x51u, 0x46u,
    0xb1u, 0x1au, 0x76u, 0x7du, 0x8au, 0x35u, 0xa8u, 0x61u,
    0x0du, 0x30u, 0x1au, 0x79u, 0xbbu, 0xa9u, 0x34u, 0x2du
#endif
};

/* 0x80c2c8: Token header magic ("NPpp") */
static constexpr uint32_t aimgrTokenMagic = 0x7070504eu;

int32_t aimgrVerifyCertificate(const char *export_name, const AimgrCertificate &certificate, const AimgrCertificateKeys &keys, AimgrCertificatePayload &payload) {
    constexpr size_t section_offset = 160;
    constexpr size_t authenticated_size = 216;
    constexpr size_t payload_offset = 176;
    constexpr size_t tag_size = 16;

    using Mac = std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)>;
    using MacContext = std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)>;
    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    Mac mac(EVP_MAC_fetch(nullptr, "CMAC", nullptr), EVP_MAC_free);
    MacContext mac_ctx(mac ? EVP_MAC_CTX_new(mac.get()) : nullptr, EVP_MAC_CTX_free);
    CipherContext cipher_ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    char cipher_name[] = "AES-256-CBC";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_CIPHER, cipher_name, 0),
        OSSL_PARAM_construct_end()
    };
    std::array<uint8_t, tag_size> computed_mac{};
    std::array<uint8_t, tag_size + EVP_MAX_BLOCK_LENGTH> decrypted_tag{};
    size_t mac_size = 0;
    int written = 0;
    int final_written = 0;
    if (!mac_ctx || !cipher_ctx
        || EVP_MAC_init(mac_ctx.get(), keys.cmac.data(), keys.cmac.size(), params) != 1
        || EVP_MAC_update(mac_ctx.get(), certificate.data() + section_offset, authenticated_size) != 1
        || EVP_MAC_final(mac_ctx.get(), computed_mac.data(), &mac_size, computed_mac.size()) != 1
        || mac_size != tag_size
        || EVP_DecryptInit_ex(cipher_ctx.get(), EVP_aes_128_ecb(), nullptr, keys.tag_decryption.data(), nullptr) != 1
        || EVP_CIPHER_CTX_set_padding(cipher_ctx.get(), 0) != 1
        || EVP_DecryptUpdate(cipher_ctx.get(), decrypted_tag.data(), &written, certificate.data() + section_offset + authenticated_size, tag_size) != 1
        || EVP_DecryptFinal_ex(cipher_ctx.get(), decrypted_tag.data() + written, &final_written) != 1
        || written + final_written != tag_size) {
        LOG_ERROR("AIMgr could not verify the certificate cryptographically");
        return RET_ERROR(SCE_SBL_ERROR_AIMGR_FAILED);
    }
    if (CRYPTO_memcmp(computed_mac.data(), decrypted_tag.data(), tag_size) != 0)
        return RET_ERROR(SCE_SBL_ERROR_AIMGR_BAD_DIGEST);

    std::copy_n(certificate.begin() + payload_offset, payload.size(), payload.begin());
    return 0;
}

int32_t aimgrBuildUnverifiedToken(const char *export_name, const AimgrTokenInput &input, const AimgrTokenKeys &keys, AimgrToken &output) {
    constexpr size_t encrypted_offset = 16;
    constexpr size_t authenticated_size = 480;
    constexpr size_t encrypted_size = authenticated_size - encrypted_offset;
    AimgrToken token{};
    for (size_t i = 0; i < sizeof(aimgrTokenMagic); ++i)
        token[i] = static_cast<uint8_t>(aimgrTokenMagic >> (i * 8));
    token[7] = 1;
    token[8] = 2;
    token[15] = 1;
    std::copy(input.nonce.begin(), input.nonce.end(), token.begin() + 16);
    std::copy(input.console_id.begin(), input.console_id.end(), token.begin() + 32);
    std::copy(input.certificate_payload.begin(), input.certificate_payload.end(), token.begin() + 48);
    for (size_t i = 0; i < sizeof(input.timestamp); ++i)
        token[128 + i] = static_cast<uint8_t>(input.timestamp >> ((7 - i) * 8));
    std::copy(input.parameters.begin(), input.parameters.end(), token.begin() + 136);

    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    CipherContext ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    std::array<uint8_t, 16> iv{};
    std::array<uint8_t, encrypted_size + EVP_MAX_BLOCK_LENGTH> encrypted{};
    int written = 0;
    int final_written = 0;
    if (!ctx || EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_cbc(), nullptr, keys.aes.data(), iv.data()) != 1
        || EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1
        || EVP_EncryptUpdate(ctx.get(), encrypted.data(), &written, token.data() + encrypted_offset, encrypted_size) != 1
        || EVP_EncryptFinal_ex(ctx.get(), encrypted.data() + written, &final_written) != 1
        || written + final_written != encrypted_size) {
        LOG_ERROR("AIMgr could not encrypt the token");
        return RET_ERROR(SCE_SBL_ERROR_AIMGR_FAILED);
    }
    std::copy_n(encrypted.begin(), encrypted_size, token.begin() + encrypted_offset);

    unsigned int mac_size = 0;
    if (!HMAC(EVP_sha256(), keys.hmac.data(), static_cast<int>(keys.hmac.size()), token.data(), authenticated_size,
            token.data() + authenticated_size, &mac_size)
        || mac_size != token.size() - authenticated_size) {
        LOG_ERROR("AIMgr could not authenticate the token");
        return RET_ERROR(SCE_SBL_ERROR_AIMGR_FAILED);
    }
    output = token;
    return 0;
}

int32_t aimgrCreatePassPhrase(const char *export_name, const uint32_t *parameters, void *pass_phrase) {
    if (!parameters || !pass_phrase)
        return RET_ERROR(SCE_SBL_ERROR_AIMGR_INVALID_ARG);
    LOG_ERROR("AIMgr cannot read IdStorage leaf 0x44: IdStorage is not emulated");
    return RET_ERROR(SCE_SBL_ERROR_AIMGR_IDSTORAGE);
}

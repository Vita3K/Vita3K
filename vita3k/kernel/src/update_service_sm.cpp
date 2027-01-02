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
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <kernel/update_service_sm.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <vector>

constexpr size_t SCE_HEADER_SIZE = 0x30;
constexpr size_t SPKG_HEADER_SIZE = 0x80;
constexpr size_t SPKG_HEADER_OFFSET = 0x400;
constexpr uint32_t SCE_MAGIC = 0x00454353;
constexpr uint32_t SCE_VERSION = 3;
constexpr uint32_t SCE_TYPE_SPKG = 3;
constexpr uint16_t SCE_ATTRIBUTE_AUTHENTICATED = 0x0040;
constexpr uint16_t SCE_ATTRIBUTE_DEVELOPMENT = 0x0080;
constexpr uint32_t MAX_SPKG_CHUNKS = 64;

static constexpr uint8_t spkgMetaKey[48] = {
#if FW_DEBUG
    0x23u,
    0xf1u,
    0xd5u,
    0x25u,
    0x24u,
    0x42u,
    0x66u,
    0xe6u,
    0xdau,
    0x7au,
    0x52u,
    0xdau,
    0x94u,
    0x46u,
    0x31u,
    0x83u,
    0x01u,
    0xeeu,
    0x8cu,
    0xc5u,
    0x8du,
    0x54u,
    0x90u,
    0x1au,
    0xe9u,
    0x4du,
    0x93u,
    0x01u,
    0x0fu,
    0x7du,
    0xeeu,
    0x6bu,
    0x37u,
    0x21u,
    0xf7u,
    0xc0u,
    0x5du,
    0xe5u,
    0xf5u,
    0x5eu,
    0xccu,
    0x39u,
    0xbdu,
    0xdbu,
    0x4au,
    0x6cu,
    0x58u,
    0x5du,
#else
    0x2eu,
    0x6fu,
    0x47u,
    0x51u,
    0xd1u,
    0x5bu,
    0x06u,
    0xc5u,
    0x1fu,
    0x57u,
    0x2au,
    0x93u,
    0x06u,
    0xe5u,
    0x2du,
    0xd7u,
    0x00u,
    0x7eu,
    0xa5u,
    0x6au,
    0x31u,
    0xd4u,
    0x59u,
    0xecu,
    0x6du,
    0x36u,
    0x81u,
    0xabu,
    0x08u,
    0x62u,
    0x55u,
    0x01u,
    0xb3u,
    0xd5u,
    0x41u,
    0xa5u,
    0x68u,
    0x75u,
    0x1du,
    0xf8u,
    0xf4u,
    0x83u,
    0x3bu,
    0xabu,
    0x4eu,
    0xfeu,
    0x05u,
    0x37u,
#endif
};

// SPKG RSA public modulus, kept in the secure module's 32-bit limb order.
static const uint32_t spkgRsaModulus[64] = {
#if FW_DEBUG
    0x914e82bdu,
    0xae612f1fu,
    0xb9a196c7u,
    0xa581d130u,
    0x799cb427u,
    0x5994468fu,
    0xd33e6082u,
    0xaa0afe2fu,
    0xe862bf3du,
    0x9d585858u,
    0x1729a981u,
    0x39f1ccf8u,
    0xd837650eu,
    0xdc56fc3du,
    0xeb817dc1u,
    0xe8fcf7e5u,
    0x972300afu,
    0x86f1ebf9u,
    0x61a4b47eu,
    0xabe8f5adu,
    0xcb2721ffu,
    0xaa7e46a6u,
    0xad195eccu,
    0xba9012bdu,
    0xd1144e82u,
    0x8d433a44u,
    0x0aad19fdu,
    0x3c8f9c18u,
    0x1d7341b6u,
    0x0f5d17a5u,
    0xc004184du,
    0x34f34dd7u,
    0x3bd5c9c1u,
    0x92e8dfb8u,
    0x5709f758u,
    0x2bb70de3u,
    0x684a4039u,
    0xbc47c5b8u,
    0xe1937aecu,
    0x1cbd408eu,
    0x443f3bcdu,
    0x9ce3f888u,
    0xcc252e22u,
    0x0b0dd437u,
    0x863ee69au,
    0x6fb2edf9u,
    0x5da0241eu,
    0x3a68aeb3u,
    0xd65ffd56u,
    0xed30b52fu,
    0x4e1b895fu,
    0x205b6a54u,
    0xe4e9b44cu,
    0x849ec878u,
    0x0b11339cu,
    0xfda1888cu,
    0xd5835e12u,
    0x245214cau,
    0xf645f18au,
    0x22b15081u,
    0x578f30feu,
    0x2002459au,
    0x47475c87u,
    0xe15249a9u,
#else
    0xb51f60bbu,
    0xf08de4d4u,
    0xb2357937u,
    0x176f9575u,
    0x88a81256u,
    0xb32f1f24u,
    0x5224eec5u,
    0x8de1d04cu,
    0x2be732edu,
    0x425521f2u,
    0xf7425975u,
    0x64584909u,
    0xa1ce23acu,
    0x68f8848du,
    0xd8d1cba2u,
    0x3386ac08u,
    0x8312899bu,
    0x7316a0cau,
    0x582659b5u,
    0x8431195au,
    0xb1e794e3u,
    0xef6a72c5u,
    0x63dd11adu,
    0x68bc36c0u,
    0x1352c53du,
    0xdc5dc418u,
    0xf356f2d3u,
    0xc3386121u,
    0xe53c8407u,
    0xfed43d63u,
    0x2045b63eu,
    0x2bf096b6u,
    0x6aaec3ebu,
    0x7975af44u,
    0xc9511e8du,
    0x4ee4e0b0u,
    0xbfd06296u,
    0xc9a1c710u,
    0xaa46432cu,
    0x960e86efu,
    0x2ea47290u,
    0x48853b36u,
    0xbd99a321u,
    0x15da0f34u,
    0x8fea8ec6u,
    0x782e925eu,
    0xf82029e9u,
    0x99e95f9fu,
    0x76a14294u,
    0xa003a95bu,
    0x3e937accu,
    0xdc8fd339u,
    0xd732986cu,
    0x6e31047bu,
    0xa1c1609bu,
    0xa3f7388fu,
    0x70cb6571u,
    0x32c038a4u,
    0x5d57e225u,
    0x3ffb959fu,
    0xd958b6cbu,
    0xc2d6dec0u,
    0xa1030e3au,
    0x99fed450u,
#endif
};

static constexpr uint8_t versionLaunchMetaKey[48] = {
#if FW_DEBUG
    0xf3u,
    0x40u,
    0x2fu,
    0x35u,
    0xf0u,
    0xdcu,
    0x26u,
    0x31u,
    0x70u,
    0x42u,
    0xf1u,
    0x6du,
    0x31u,
    0x98u,
    0x81u,
    0x78u,
    0x4du,
    0x9bu,
    0x7du,
    0xddu,
    0x7du,
    0x5bu,
    0xfau,
    0xefu,
    0x97u,
    0xc7u,
    0x8cu,
    0x9du,
    0x30u,
    0x11u,
    0x1au,
    0xfcu,
    0x7fu,
    0xd7u,
    0x65u,
    0x7cu,
    0xc5u,
    0xd4u,
    0x41u,
    0xbbu,
    0x9au,
    0xd6u,
    0xe1u,
    0xcdu,
    0x0au,
    0xd6u,
    0x9bu,
    0xeau,
#else
    0x77u,
    0xe3u,
    0x88u,
    0xfbu,
    0x9au,
    0xc7u,
    0x8au,
    0x00u,
    0xbau,
    0x7au,
    0x74u,
    0x66u,
    0x10u,
    0xa0u,
    0xdfu,
    0x76u,
    0x35u,
    0x09u,
    0x19u,
    0xf5u,
    0x41u,
    0x97u,
    0x4eu,
    0x14u,
    0x39u,
    0xadu,
    0x76u,
    0xaau,
    0x96u,
    0x32u,
    0x7cu,
    0xe2u,
    0x41u,
    0xf2u,
    0xd4u,
    0xf7u,
    0xe5u,
    0xb1u,
    0x06u,
    0x75u,
    0x7au,
    0xbcu,
    0xf4u,
    0x81u,
    0x92u,
    0xb9u,
    0x39u,
    0x44u,
#endif
};

static const uint32_t versionLaunchRsaModulus[64] = {
#if FW_DEBUG
    0xf3d12f98u,
    0xfa224657u,
    0xecdb5b49u,
    0x9ca255efu,
    0x661d7fa5u,
    0x58f253fau,
    0x53669572u,
    0x8f32146du,
    0xa572bb8cu,
    0x2c1e1237u,
    0xe76318edu,
    0x38fb066eu,
    0xe63e5bc0u,
    0x8694eb88u,
    0x89f33730u,
    0x90af955cu,
    0xccb72657u,
    0x552f6cceu,
    0x3330f6b8u,
    0x80170783u,
    0x604f492au,
    0x965cfb30u,
    0x6e99a0bbu,
    0x424aff40u,
    0xd1c8ba0fu,
    0x1aaa52ebu,
    0x57c31b1cu,
    0x72065ee9u,
    0x36906613u,
    0x576c26aeu,
    0x64af99d7u,
    0xfd769cf6u,
    0xa581b31eu,
    0x39e9bca4u,
    0x37ec0f5au,
    0x3a83b140u,
    0xc988368bu,
    0xfe847c63u,
    0x7e711430u,
    0x1b2d7e4du,
    0xdcbc32bdu,
    0xd4283f38u,
    0xaa21a34cu,
    0x52900e69u,
    0x2d7a214eu,
    0x13e97244u,
    0xfaeda2beu,
    0xa22f2270u,
    0x44ce76a1u,
    0x7dffc132u,
    0xc368bd83u,
    0x9780b87fu,
    0x2db1f67fu,
    0x0a52ce33u,
    0xe35c3857u,
    0x7a390971u,
    0x93f25dc7u,
    0x1577dd50u,
    0x8ede9607u,
    0xe7c2908au,
    0x59fbd9a3u,
    0x28424b0du,
    0xb0717310u,
    0x33922715u,
#else
    0x37d91eb1u,
    0x672d07e6u,
    0xe5aaf141u,
    0xe7378c30u,
    0xe893b8e5u,
    0xc0c47430u,
    0x58daf6b2u,
    0x08a5cf95u,
    0x330ab1f8u,
    0xbe32d6a4u,
    0x43766004u,
    0x670e6865u,
    0x1bc3dc70u,
    0xa7d0e6f0u,
    0xf3e6b20cu,
    0x6ec31ee6u,
    0xb0e45dadu,
    0xa82c6b2fu,
    0xf5fd5665u,
    0xcb2d69e6u,
    0x8fad21c0u,
    0xe21d700bu,
    0x91235667u,
    0xaf6c7179u,
    0x8ffe0083u,
    0xf9bf5277u,
    0x7cc72df3u,
    0x8cb34dccu,
    0x5820675cu,
    0xcc739795u,
    0x10e25feau,
    0xacccd978u,
    0xc2940515u,
    0x6f21de58u,
    0x4db84787u,
    0xd880384au,
    0xe6c4c4fau,
    0xfaa4728du,
    0x8c92cdaeu,
    0x0261d8ebu,
    0xf74c9be4u,
    0xc86ef999u,
    0x6e518ca9u,
    0x78259318u,
    0xb37d021eu,
    0xb8c43854u,
    0x37ca5418u,
    0x9321b6eeu,
    0x699cb903u,
    0xa8ffd32au,
    0xab2a3507u,
    0x6a6d7f6bu,
    0xe2928b0au,
    0xa8125c74u,
    0x944b9da2u,
    0xb707b048u,
    0x76aef96fu,
    0x89e52d44u,
    0xbe837987u,
    0x5506dafeu,
    0x67a6d326u,
    0xbd80c507u,
    0x49916e3bu,
    0x9d923932u,
#endif
};

static constexpr uint32_t SPKG_RSA_EXPONENT = 0x00010001u;

bool read_little_endian(std::span<const uint8_t> bytes, size_t offset, size_t width, uint64_t &value) {
    if (width > sizeof(value) || offset > bytes.size() || width > bytes.size() - offset)
        return false;

    value = 0;
    for (size_t i = 0; i < width; ++i)
        value |= static_cast<uint64_t>(bytes[offset + i]) << (i * 8);
    return true;
}

int32_t bad_spkg_header() {
    return static_cast<int32_t>(SCE_SBL_ERROR_UPD_BAD_HEADER);
}

namespace {
constexpr size_t CF_HEADER_SIZE = 0x400;
constexpr size_t CF_METADATA_OFFSET = 0x70;
constexpr size_t CF_METADATA_HEADER_SIZE = 0x20;
constexpr size_t CF_METADATA_SECTION_SIZE = 0x30;
constexpr uint32_t CF_HASH_HMAC_SHA256 = 6;
constexpr uint32_t CF_ENCRYPTION_NONE = 1;
constexpr uint32_t CF_ENCRYPTION_AES128_CTR = 3;

struct CfSection {
    uint64_t offset{};
    uint64_t size{};
    uint32_t type{};
    uint32_t index{};
    uint32_t hash_algorithm{};
    uint32_t hash_key_index{};
    uint32_t encryption_algorithm{};
    uint32_t key_index{};
    uint32_t iv_index{};
    uint32_t compression_algorithm{};
};

bool decrypt_cbc(std::span<uint8_t> bytes, const uint8_t *key, const uint8_t *iv, bool aes256) {
    if ((bytes.size() & 0xf) != 0 || bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        return false;

    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int written = 0;
    int final_written = 0;
    const EVP_CIPHER *cipher = aes256 ? EVP_aes_256_cbc() : EVP_aes_128_cbc();
    return context
        && EVP_DecryptInit_ex(context.get(), cipher, nullptr, key, iv) == 1
        && EVP_CIPHER_CTX_set_padding(context.get(), 0) == 1
        && EVP_DecryptUpdate(context.get(), bytes.data(), &written, bytes.data(), static_cast<int>(bytes.size())) == 1
        && EVP_DecryptFinal_ex(context.get(), bytes.data() + written, &final_written) == 1
        && static_cast<size_t>(written + final_written) == bytes.size();
}

bool decrypt_ctr(std::span<uint8_t> bytes, const uint8_t *key, const uint8_t *iv) {
    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int written = 0;
    int final_written = 0;
    if (!context || EVP_DecryptInit_ex(context.get(), EVP_aes_128_ctr(), nullptr, key, iv) != 1)
        return false;

    size_t offset = 0;
    while (offset < bytes.size()) {
        const size_t chunk_size = std::min(bytes.size() - offset, static_cast<size_t>(1u << 20));
        if (EVP_DecryptUpdate(context.get(), bytes.data() + offset, &written, bytes.data() + offset, static_cast<int>(chunk_size)) != 1
            || written != static_cast<int>(chunk_size))
            return false;
        offset += chunk_size;
    }
    return EVP_DecryptFinal_ex(context.get(), bytes.data() + bytes.size(), &final_written) == 1 && final_written == 0;
}

bool compute_hmac_sha256(std::span<const uint8_t> key, std::span<const uint8_t> data, std::array<uint8_t, 32> &digest) {
    using Mac = std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)>;
    using MacContext = std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)>;
    Mac mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr), EVP_MAC_free);
    MacContext context(mac ? EVP_MAC_CTX_new(mac.get()) : nullptr, EVP_MAC_CTX_free);
    char digest_name[] = "SHA256";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
        OSSL_PARAM_construct_end()
    };
    size_t digest_size = 0;
    return context
        && EVP_MAC_init(context.get(), key.data(), key.size(), params) == 1
        && EVP_MAC_update(context.get(), data.data(), data.size()) == 1
        && EVP_MAC_final(context.get(), digest.data(), &digest_size, digest.size()) == 1
        && digest_size == digest.size();
}

std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> make_spkg_public_key(const uint32_t *modulus_limbs) {
    std::array<uint8_t, sizeof(spkgRsaModulus)> modulus{};
    const auto *modulus_bytes = reinterpret_cast<const uint8_t *>(modulus_limbs);
    std::copy_n(modulus_bytes, modulus.size(), modulus.begin());
    std::unique_ptr<BIGNUM, decltype(&BN_free)> modulus_bn(BN_bin2bn(modulus.data(), static_cast<int>(modulus.size()), nullptr), BN_free);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> exponent_bn(BN_new(), BN_free);
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    if (!modulus_bn || !exponent_bn || !builder || !context || BN_set_word(exponent_bn.get(), SPKG_RSA_EXPONENT) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulus_bn.get()) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponent_bn.get()) != 1
        || EVP_PKEY_fromdata_init(context.get()) != 1)
        return key;

    std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    EVP_PKEY *raw_key = nullptr;
    if (!params || EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return key;
    key.reset(raw_key);
    return key;
}

int32_t verify_spkg_signature(std::span<const uint8_t> header, uint32_t input_size, const uint32_t *rsa_modulus) {
    constexpr size_t signature_size = 256;
    if (input_size > header.size() || signature_size > header.size() - input_size)
        return bad_spkg_header();

    using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    auto key = make_spkg_public_key(rsa_modulus);
    DigestContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!key || !context || EVP_DigestVerifyInit(context.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1)
        return static_cast<int32_t>(SCE_SBL_ERROR_UPD_VERIFY_FAILED);
    const int result = EVP_DigestVerify(context.get(), header.data() + input_size, signature_size, header.data(), input_size);
    if (result == 1)
        return 0;
    return result == 0 ? static_cast<int32_t>(SCE_SBL_ERROR_UPD_BAD_DIGEST)
                       : static_cast<int32_t>(SCE_SBL_ERROR_UPD_VERIFY_FAILED);
}

bool read_cf_section(std::span<const uint8_t> bytes, size_t offset, CfSection &section) {
    uint64_t value = 0;
    if (!read_little_endian(bytes, offset, 8, section.offset)
        || !read_little_endian(bytes, offset + 8, 8, section.size))
        return false;
    const size_t fields[] = { offset + 16, offset + 20, offset + 24, offset + 28, offset + 32, offset + 36, offset + 40, offset + 44 };
    uint32_t *outputs[] = { &section.type, &section.index, &section.hash_algorithm, &section.hash_key_index,
        &section.encryption_algorithm, &section.key_index, &section.iv_index, &section.compression_algorithm };
    for (size_t i = 0; i < std::size(fields); ++i) {
        if (!read_little_endian(bytes, fields[i], 4, value))
            return false;
        *outputs[i] = static_cast<uint32_t>(value);
    }
    return true;
}

int32_t verify_cf_sections(std::span<const uint8_t> package, uint64_t cf_file_size, uint32_t key_count,
    std::span<const CfSection> sections, std::span<const uint8_t> key_pool,
    UpdateServiceSpkgMetadata &metadata, std::array<std::vector<uint8_t>, 3> &decrypted_segments) {
    constexpr std::array<uint32_t, 8> hash_key_slots{ 0xffffffffu, 7, 6, 2, 2, 0x21, 4, 2 };
    constexpr std::array<uint32_t, 6> encryption_key_slots{ 0xffffffffu, 0, 1, 1, 2, 2 };
    constexpr std::array<uint32_t, 6> encryption_iv_slots{ 0xffffffffu, 0, 1, 1, 1, 1 };
    std::array<bool, 3> found{};
    std::array<uint8_t, 64> decrypted_header_segment{};
    for (const auto &section : sections) {
        const uint64_t section_end = section.offset + section.size;
        if (section_end < section.offset || section.offset < CF_HEADER_SIZE || section_end > cf_file_size
            || cf_file_size > package.size())
            return bad_spkg_header();
        if (section.hash_algorithm == 0 || section.hash_algorithm >= hash_key_slots.size()
            || section.hash_key_index > key_count
            || hash_key_slots[section.hash_algorithm] > key_count - section.hash_key_index)
            return bad_spkg_header();
        if (section.compression_algorithm != 1 && section.compression_algorithm != 2)
            return bad_spkg_header();
        if (section.encryption_algorithm == 0 || section.encryption_algorithm >= encryption_key_slots.size())
            return bad_spkg_header();
        if (section.encryption_algorithm == CF_ENCRYPTION_NONE) {
            if (section.key_index != std::numeric_limits<uint32_t>::max()
                || section.iv_index != std::numeric_limits<uint32_t>::max())
                return bad_spkg_header();
        } else if (section.key_index > key_count
            || encryption_key_slots[section.encryption_algorithm] > key_count - section.key_index
            || section.iv_index > key_count
            || encryption_iv_slots[section.encryption_algorithm] > key_count - section.iv_index) {
            return bad_spkg_header();
        }

        const bool is_required_segment = section.type >= 1 && section.type <= 3 && section.index == section.type;
        if (!is_required_segment || section.size == 0)
            continue;
        const size_t segment_index = section.type - 1;
        if (found[segment_index] || section.hash_algorithm != CF_HASH_HMAC_SHA256
            || (section.encryption_algorithm != CF_ENCRYPTION_NONE
                && section.encryption_algorithm != CF_ENCRYPTION_AES128_CTR))
            return bad_spkg_header();

        std::vector<uint8_t> plaintext;
        try {
            plaintext.assign(package.begin() + static_cast<size_t>(section.offset), package.begin() + static_cast<size_t>(section_end));
        } catch (const std::bad_alloc &) {
            return static_cast<int32_t>(SCE_SBL_ERROR_UPD_NO_MEMORY);
        }
        if (section.encryption_algorithm == CF_ENCRYPTION_AES128_CTR
            && !decrypt_ctr(plaintext, key_pool.data() + size_t(section.key_index) * 16,
                key_pool.data() + size_t(section.iv_index) * 16))
            return static_cast<int32_t>(SCE_SBL_ERROR_UPD_VERIFY_FAILED);

        std::array<uint8_t, 32> digest{};
        const auto hmac_key = key_pool.subspan((size_t(section.hash_key_index) + 2) * 16, 32);
        if (!compute_hmac_sha256(hmac_key, plaintext, digest))
            return static_cast<int32_t>(SCE_SBL_ERROR_UPD_VERIFY_FAILED);
        const auto expected_digest = key_pool.subspan(size_t(section.hash_key_index) * 16, 32);
        if (CRYPTO_memcmp(digest.data(), expected_digest.data(), digest.size()) != 0)
            return static_cast<int32_t>(SCE_SBL_ERROR_UPD_BAD_DIGEST);
        found[segment_index] = true;
        if (segment_index == 0) {
            if (plaintext.size() < decrypted_header_segment.size())
                return bad_spkg_header();
            std::copy_n(plaintext.begin(), decrypted_header_segment.size(), decrypted_header_segment.begin());
        }
        decrypted_segments[segment_index] = std::move(plaintext);
    }

    uint64_t inner_magic = 0;
    uint64_t segment_spkg_type = 0;
    if (!std::all_of(found.begin(), found.end(), [](bool value) { return value; })
        || !read_little_endian(decrypted_header_segment, 0, 4, inner_magic)
        || !read_little_endian(decrypted_header_segment, 4, 4, segment_spkg_type)
        || inner_magic != 4 || segment_spkg_type != metadata.spkg_type)
        return bad_spkg_header();
    return 0;
}
} // namespace

namespace {
int32_t process_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata,
    std::vector<uint8_t> *extracted, uint32_t expected_spkg_type, const uint8_t *metadata_key,
    const uint32_t *rsa_modulus);
int32_t inspect_spkg_header_for_type(std::span<const uint8_t> header_prefix, uint64_t package_size,
    UpdateServiceSpkgMetadata &metadata, uint32_t expected_spkg_type);
} // namespace

int32_t update_service_sm::verify_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata) {
    return process_spkg_package(package, metadata, nullptr, 23, spkgMetaKey, spkgRsaModulus);
}

int32_t update_service_sm::verify_version_launch_spkg_package(std::span<const uint8_t> package,
    UpdateServiceSpkgMetadata &metadata) {
    return process_spkg_package(package, metadata, nullptr, 27, versionLaunchMetaKey, versionLaunchRsaModulus);
}

int32_t update_service_sm::extract_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata,
    std::vector<uint8_t> &extracted) {
    extracted.clear();
    return process_spkg_package(package, metadata, &extracted, 23, spkgMetaKey, spkgRsaModulus);
}

int32_t update_service_sm::extract_version_launch_spkg_package(std::span<const uint8_t> package,
    UpdateServiceSpkgMetadata &metadata, std::vector<uint8_t> &extracted) {
    extracted.clear();
    return process_spkg_package(package, metadata, &extracted, 27, versionLaunchMetaKey, versionLaunchRsaModulus);
}

namespace {
int32_t process_spkg_package(std::span<const uint8_t> package, UpdateServiceSpkgMetadata &metadata,
    std::vector<uint8_t> *extracted, uint32_t expected_spkg_type, const uint8_t *metadata_key,
    const uint32_t *rsa_modulus) {
    if (package.size() < CF_HEADER_SIZE + SPKG_HEADER_SIZE)
        return bad_spkg_header();

    const auto header_prefix = package.first(SPKG_HEADER_OFFSET + SPKG_HEADER_SIZE);
    const int32_t inspect_result = inspect_spkg_header_for_type(header_prefix, package.size(), metadata,
        expected_spkg_type);
    if (inspect_result < 0)
        return inspect_result;

    std::array<uint8_t, CF_HEADER_SIZE> header{};
    std::copy_n(package.begin(), header.size(), header.begin());
    if (!decrypt_cbc(std::span<uint8_t>(header).subspan(0x30, 0x40), metadata_key, metadata_key + 0x20, true)
        || !decrypt_cbc(std::span<uint8_t>(header).subspan(0x70), header.data() + 0x30, header.data() + 0x50, false))
        return static_cast<int32_t>(SCE_SBL_ERROR_UPD_VERIFY_FAILED);

    uint64_t signature_input_length = 0;
    uint64_t signature_type = 0;
    uint64_t section_count = 0;
    uint64_t key_count = 0;
    uint64_t optional_header_size = 0;
    uint64_t reserved = 0;
    if (!read_little_endian(header, CF_METADATA_OFFSET, 8, signature_input_length)
        || !read_little_endian(header, CF_METADATA_OFFSET + 8, 4, signature_type)
        || !read_little_endian(header, CF_METADATA_OFFSET + 12, 4, section_count)
        || !read_little_endian(header, CF_METADATA_OFFSET + 16, 4, key_count)
        || !read_little_endian(header, CF_METADATA_OFFSET + 20, 4, optional_header_size)
        || !read_little_endian(header, CF_METADATA_OFFSET + 24, 8, reserved)
        || signature_type != 5 || section_count < 3
        || !signature_input_length || (signature_input_length & 0xf) != 0
        || (optional_header_size & 0xf) != 0 || reserved != 0
        || signature_input_length != SPKG_HEADER_OFFSET - 256)
        return bad_spkg_header();

    const uint64_t metadata_end = optional_header_size + 0x10f + 256
        + section_count * CF_METADATA_SECTION_SIZE + key_count * 16;
    if (metadata_end < optional_header_size || (metadata_end & ~uint64_t{ 0x7f }) > SPKG_HEADER_OFFSET)
        return bad_spkg_header();
    const int32_t signature_result = verify_spkg_signature(header, static_cast<uint32_t>(signature_input_length), rsa_modulus);
    if (signature_result < 0)
        return signature_result;

    const uint64_t section_table_size = section_count * CF_METADATA_SECTION_SIZE;
    const uint64_t key_pool_offset = CF_METADATA_OFFSET + CF_METADATA_HEADER_SIZE + section_table_size;
    const uint64_t key_pool_size = key_count * 16;
    if (key_pool_offset > header.size() || key_pool_size > header.size() - key_pool_offset
        || optional_header_size > header.size() - key_pool_offset - key_pool_size)
        return bad_spkg_header();

    std::vector<CfSection> sections;
    try {
        sections.resize(static_cast<size_t>(section_count));
    } catch (const std::bad_alloc &) {
        return static_cast<int32_t>(SCE_SBL_ERROR_UPD_NO_MEMORY);
    }
    for (size_t i = 0; i < sections.size(); ++i) {
        if (!read_cf_section(header, CF_METADATA_OFFSET + CF_METADATA_HEADER_SIZE + i * CF_METADATA_SECTION_SIZE, sections[i]))
            return bad_spkg_header();
    }
    const auto key_pool = std::span<const uint8_t>(header).subspan(static_cast<size_t>(key_pool_offset), static_cast<size_t>(key_pool_size));
    std::array<std::vector<uint8_t>, 3> decrypted_segments;
    uint64_t file_size = 0;
    if (!read_little_endian(package, 32, 8, file_size))
        return bad_spkg_header();
    const int32_t section_result = verify_cf_sections(package, file_size, static_cast<uint32_t>(key_count), sections, key_pool,
        metadata, decrypted_segments);
    if (section_result < 0)
        return section_result;

    const auto package_info = std::span<const uint8_t>(decrypted_segments[0]);
    const auto chunk_info = std::span<const uint8_t>(decrypted_segments[1]);
    const auto payload = std::span<const uint8_t>(decrypted_segments[2]);
    uint64_t info_magic = 0;
    uint64_t info_type = 0;
    uint64_t info_version = 0;
    uint64_t info_final_size = 0;
    uint64_t info_decrypted_size = 0;
    uint64_t chunk_offset = 0;
    uint64_t chunk_size = 0;
    uint64_t chunk_index = 0;
    uint64_t chunk_count = 0;
    uint64_t qa_flags = 0;
    uint64_t target_flags = 0;
    if (package_info.size() != 64 || chunk_info.size() != 64
        || payload.size() != metadata.decrypted_size
        || !read_little_endian(package_info, 0, 4, info_magic)
        || !read_little_endian(package_info, 4, 4, info_type)
        || !read_little_endian(package_info, 16, 8, info_version)
        || !read_little_endian(package_info, 24, 8, info_final_size)
        || !read_little_endian(package_info, 32, 8, info_decrypted_size)
        || !read_little_endian(package_info, 40, 4, qa_flags)
        || !read_little_endian(package_info, 44, 4, target_flags)
        || !read_little_endian(chunk_info, 16, 8, chunk_offset)
        || !read_little_endian(chunk_info, 24, 8, chunk_size)
        || !read_little_endian(chunk_info, 32, 8, chunk_index)
        || !read_little_endian(chunk_info, 40, 8, chunk_count)
        || info_magic != 4 || info_type != metadata.spkg_type || info_version != metadata.version
        || info_final_size != metadata.final_size || info_decrypted_size != metadata.decrypted_size
        || chunk_offset != metadata.chunk_offset || chunk_index != metadata.chunk_index || chunk_count != metadata.chunk_count
        || chunk_size != metadata.chunk_size)
        return bad_spkg_header();

    metadata.qa_flags = static_cast<uint32_t>(qa_flags);
    metadata.target_flags = static_cast<uint32_t>(target_flags);
    if (!extracted)
        return 0;

    constexpr size_t EXTRACTED_RECORDS_OFFSET = SPKG_HEADER_OFFSET;
    constexpr size_t EXTRACTED_PAYLOAD_OFFSET = SPKG_HEADER_OFFSET + 2 * 64;
    if (payload.size() > std::numeric_limits<size_t>::max() - EXTRACTED_PAYLOAD_OFFSET
        || EXTRACTED_PAYLOAD_OFFSET + payload.size() > package.size())
        return bad_spkg_header();

    try {
        extracted->resize(EXTRACTED_PAYLOAD_OFFSET + payload.size());
    } catch (const std::bad_alloc &) {
        return static_cast<int32_t>(SCE_SBL_ERROR_UPD_NO_MEMORY);
    }
    std::copy_n(package.begin(), SPKG_HEADER_OFFSET, extracted->begin());
    std::copy(package_info.begin(), package_info.end(), extracted->begin() + EXTRACTED_RECORDS_OFFSET);
    std::copy(chunk_info.begin(), chunk_info.end(), extracted->begin() + EXTRACTED_RECORDS_OFFSET + 64);
    std::copy(payload.begin(), payload.end(), extracted->begin() + EXTRACTED_PAYLOAD_OFFSET);
    return 0;
}
} // namespace

namespace {
int32_t inspect_spkg_header_for_type(std::span<const uint8_t> header_prefix, uint64_t package_size,
    UpdateServiceSpkgMetadata &metadata, uint32_t expected_spkg_type) {
    if (header_prefix.size() < SCE_HEADER_SIZE || package_size < SCE_HEADER_SIZE)
        return bad_spkg_header();

    uint64_t magic = 0;
    uint64_t sce_version = 0;
    uint64_t attribute = 0;
    uint64_t sce_type = 0;
    uint64_t ext_header_size = 0;
    uint64_t header_length = 0;
    uint64_t cf_file_size = 0;
    uint64_t file_size = 0;
    uint64_t version_extension = 0;
    if (!read_little_endian(header_prefix, 0, sizeof(uint32_t), magic)
        || !read_little_endian(header_prefix, 4, sizeof(uint32_t), sce_version)
        || !read_little_endian(header_prefix, 8, sizeof(uint16_t), attribute)
        || !read_little_endian(header_prefix, 10, sizeof(uint16_t), sce_type)
        || !read_little_endian(header_prefix, 12, sizeof(uint32_t), ext_header_size)
        || !read_little_endian(header_prefix, 16, sizeof(uint64_t), header_length)
        || !read_little_endian(header_prefix, 24, sizeof(uint64_t), cf_file_size)
        || !read_little_endian(header_prefix, 32, sizeof(uint64_t), file_size)
        || !read_little_endian(header_prefix, 40, sizeof(uint64_t), version_extension)
        || magic != SCE_MAGIC || sce_version != SCE_VERSION || sce_type != SCE_TYPE_SPKG
        || (attribute & SCE_ATTRIBUTE_AUTHENTICATED) == 0
        || (attribute & SCE_ATTRIBUTE_DEVELOPMENT) != 0 || ext_header_size != 0
        || version_extension != 0
        || header_length != SPKG_HEADER_OFFSET || header_length > package_size
        || header_length > header_prefix.size())
        return bad_spkg_header();

    const size_t spkg_header_offset = static_cast<size_t>(header_length);
    if (SPKG_HEADER_SIZE > header_prefix.size() - spkg_header_offset
        || SPKG_HEADER_SIZE > package_size - spkg_header_offset
        || file_size < header_length || file_size > package_size
        || cf_file_size != file_size - header_length)
        return bad_spkg_header();

    const auto spkg_header = header_prefix.subspan(spkg_header_offset, SPKG_HEADER_SIZE);
    uint64_t package_magic = 0;
    uint64_t spkg_type = 0;
    uint64_t version = 0;
    uint64_t final_size = 0;
    uint64_t decrypted_size = 0;
    uint64_t chunk_offset = 0;
    uint64_t chunk_size = 0;
    uint64_t chunk_index = 0;
    uint64_t chunk_count = 0;
    if (!read_little_endian(spkg_header, 0, sizeof(uint32_t), package_magic)
        || !read_little_endian(spkg_header, 4, sizeof(uint32_t), spkg_type)
        || !read_little_endian(spkg_header, 16, sizeof(uint64_t), version)
        || !read_little_endian(spkg_header, 24, sizeof(uint64_t), final_size)
        || !read_little_endian(spkg_header, 32, sizeof(uint64_t), decrypted_size)
        || !read_little_endian(spkg_header, 80, sizeof(uint64_t), chunk_offset)
        || !read_little_endian(spkg_header, 88, sizeof(uint64_t), chunk_size)
        || !read_little_endian(spkg_header, 96, sizeof(uint64_t), chunk_index)
        || !read_little_endian(spkg_header, 104, sizeof(uint64_t), chunk_count))
        return bad_spkg_header();

    if (package_magic != 4 || spkg_type != expected_spkg_type
        || version > std::numeric_limits<uint32_t>::max()
        || !final_size || !decrypted_size || !chunk_size || !chunk_count
        || chunk_index == 0 || chunk_index > chunk_count
        || chunk_index > std::numeric_limits<uint32_t>::max()
        || chunk_count > MAX_SPKG_CHUNKS || chunk_count > std::numeric_limits<uint32_t>::max()
        || chunk_size > final_size
        || chunk_offset > std::numeric_limits<uint64_t>::max() - chunk_size)
        return bad_spkg_header();

    metadata = {
        static_cast<uint32_t>(spkg_type),
        static_cast<uint32_t>(version),
        final_size,
        decrypted_size,
        chunk_offset,
        chunk_size,
        static_cast<uint32_t>(chunk_index),
        static_cast<uint32_t>(chunk_count),
    };
    return 0;
}
} // namespace

int32_t update_service_sm::inspect_spkg_header(std::span<const uint8_t> header_prefix, uint64_t package_size,
    UpdateServiceSpkgMetadata &metadata) {
    return inspect_spkg_header_for_type(header_prefix, package_size, metadata, 23);
}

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

#include <packages/authmgr.h>
#include <packages/npdrm.h>

#include <kernel/types.h>
#include <pfsmgr/functions.h>
#include <util/bytes.h>
#include <util/log.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <system_error>

namespace npdrm {
struct NpDrmActivationKeyMaterial {
    unsigned char activationKey[16];
    unsigned char keyTableIndexKey[16];
    unsigned char bindingSeed[32];
    unsigned char prime[20];
    unsigned char coefficientA[20];
    unsigned char coefficientB[20];
    unsigned char order[20];
    unsigned char baseX[20];
    unsigned char baseY[20];
    unsigned char encryptionPadding[8];
};

static_assert(sizeof(NpDrmActivationKeyMaterial) == 0xC0);

const NpDrmActivationKeyMaterial gNpDrmEncryptedActivationKeyMaterial = {
    .activationKey = { 0x3b, 0x88, 0xe5, 0x12, 0x5f, 0x0a, 0xc0, 0x49, 0xfe, 0x6c, 0xd9, 0x02, 0x3c, 0x53, 0x32, 0x8a },
    .keyTableIndexKey = { 0x6c, 0x2a, 0xcd, 0x4e, 0x7f, 0x3a, 0x14, 0x84, 0x57, 0x31, 0x1b, 0x7c, 0x06, 0x0e, 0xef, 0xfb },
    .bindingSeed = { 0x8e, 0x78, 0x02, 0x8a, 0x34, 0xb6, 0xfd, 0xb1, 0xf9, 0xdb, 0xd9, 0x93, 0x5f, 0xbc, 0xeb, 0xe4, 0xbe, 0x73, 0x0d, 0x21, 0x71, 0x83, 0x5c, 0x37, 0x2e, 0x64, 0xaf, 0x0b, 0xa5, 0x3a, 0xc2, 0x13 },
    .prime = { 0x15, 0xa3, 0xc2, 0xcc, 0xcf, 0xa8, 0xdc, 0x23, 0x3a, 0x70, 0x16, 0x2f, 0x69, 0xcd, 0xd4, 0x38, 0x42, 0x65, 0x06, 0x2e },
    .coefficientA = { 0x60, 0x69, 0xd3, 0xd2, 0x53, 0xc3, 0x57, 0x92, 0x9d, 0x8b, 0x9d, 0xc8, 0xaa, 0xe1, 0x19, 0xcc, 0xd2, 0x7a, 0xd0, 0x14 },
    .coefficientB = { 0xe8, 0x07, 0x23, 0xad, 0x3f, 0x69, 0xc0, 0x57, 0xb0, 0x6a, 0x95, 0x3d, 0x75, 0x93, 0x5c, 0xe1, 0x16, 0x3a, 0x28, 0x55 },
    .order = { 0x80, 0x97, 0x1c, 0x55, 0x30, 0x5f, 0xba, 0xcf, 0xf4, 0xf5, 0x38, 0xf4, 0xd9, 0x98, 0x62, 0xb4, 0x5b, 0xf1, 0xcd, 0xab },
    .baseX = { 0x1d, 0x89, 0x93, 0xf3, 0xd1, 0xf3, 0x30, 0xa1, 0x10, 0x84, 0x0c, 0x78, 0x0d, 0x72, 0xf7, 0x51, 0x61, 0x7b, 0xbb, 0x36 },
    .baseY = { 0x03, 0xaf, 0x15, 0xc2, 0x68, 0xfe, 0x61, 0xf8, 0x83, 0x9e, 0x16, 0xd3, 0x83, 0x90, 0xe3, 0x36, 0x91, 0x21, 0x45, 0x9c },
    .encryptionPadding = { 0x7c, 0xb0, 0x74, 0xec, 0x1b, 0xda, 0xe9, 0x6f },
};

static NpDrmActivationKeyMaterial gNpDrmActivationKeyMaterial{};
std::mutex activation_key_material_mutex;
bool activation_key_material_initialized = false;

static bool load_activation_key_material() {
    const std::lock_guard lock(activation_key_material_mutex);
    std::memcpy(&gNpDrmActivationKeyMaterial, &gNpDrmEncryptedActivationKeyMaterial,
        sizeof(gNpDrmActivationKeyMaterial));
    auto material_bytes = std::span<uint8_t>(reinterpret_cast<uint8_t *>(&gNpDrmActivationKeyMaterial),
        sizeof(gNpDrmActivationKeyMaterial));
    if (!authmgr::decrypt_ekc(material_bytes, 0)) {
        activation_key_material_initialized = false;
        OPENSSL_cleanse(&gNpDrmActivationKeyMaterial, sizeof(gNpDrmActivationKeyMaterial));
        LOG_ERROR("Cannot decrypt AuthMgr activation key material with EKC");
        return false;
    }

    activation_key_material_initialized = true;
    return true;
}

static int crypt_aes_blocks(void *buffer, size_t size, const void *key, void **end, const bool encrypt) {
    auto *buffer_bytes = static_cast<std::uint8_t *>(buffer);
    const auto block_size = size & ~size_t{ 0x0F };
    if (end)
        *end = buffer_bytes ? buffer_bytes + block_size : nullptr;
    if ((!buffer_bytes && block_size) || !key
        || block_size > static_cast<size_t>(std::numeric_limits<int>::max()))
        return -1;
    if (!block_size)
        return 0;

    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(
        EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context)
        return -1;
    const auto initialized = encrypt
        ? EVP_EncryptInit_ex(context.get(), EVP_aes_128_ecb(), nullptr,
              static_cast<const unsigned char *>(key), nullptr)
        : EVP_DecryptInit_ex(context.get(), EVP_aes_128_ecb(), nullptr,
              static_cast<const unsigned char *>(key), nullptr);
    if (initialized != 1 || EVP_CIPHER_CTX_set_padding(context.get(), 0) != 1)
        return -1;

    int output_size = 0;
    int final_size = 0;
    return EVP_CipherUpdate(context.get(), buffer_bytes, &output_size,
               buffer_bytes, static_cast<int>(block_size))
                == 1
            && output_size == static_cast<int>(block_size)
            && EVP_CipherFinal_ex(context.get(), buffer_bytes + output_size, &final_size) == 1
            && final_size == 0
        ? 0
        : -1;
}

static int NpDrmAesEncrypt(void *buffer, size_t size, const void *key, void **end) {
    return crypt_aes_blocks(buffer, size, key, end, true);
}

static int NpDrmAesDecrypt(void *buffer, size_t size, const void *key, void **end) {
    return crypt_aes_blocks(buffer, size, key, end, false);
}

namespace fs = std::filesystem;

static std::mutex activation_data_mutex;
static NpDrmActivationCache gNpDrmActivationCache;
static SceKernelOpenPsId gNpDrmOpenPsId{};
static fs::path gNpDrmActivationPath;
static bool gNpDrmActivationValid = false;

std::optional<std::array<std::uint8_t, 16>> derive_native_rif_key(const SceNpDrmLicense &license) {
    const std::lock_guard lock(activation_data_mutex);
    if (is_no_npdrm_fake_aid(license.account_id))
        return std::nullopt;

    const auto drm_type = static_cast<std::uint16_t>(byte_swap(license.license_flags) & 0xFF);
    if (rif_requires_activation(license) && !gNpDrmActivationValid)
        return std::nullopt;
    OPENSSL_cleanse(gNpDrmActivationCache.data.secondary_key_table, 256);
    std::memcpy(gNpDrmActivationCache.data.secondary_key_table[0], license.key2, 16);
    std::memcpy(gNpDrmActivationCache.data.secondary_key_table[6], &license, 112);
    if (drm_type == 13) {
        std::memcpy(gNpDrmActivationCache.data.secondary_key_table[4], gNpDrmActivationKeyMaterial.bindingSeed, 16);
        std::memcpy(gNpDrmActivationCache.data.secondary_key_table[5], gNpDrmActivationKeyMaterial.bindingSeed + 16, 16);
    } else {
        std::memcpy(gNpDrmActivationCache.data.secondary_key_table[4], gNpDrmActivationCache.data.primary_key_table[0], 16);
        std::memcpy(gNpDrmActivationCache.data.secondary_key_table[5], gNpDrmActivationCache.data.primary_key_table[1], 16);
    }

    if (!authmgr::decrypt_bind_data(
            std::span<std::uint8_t>(gNpDrmActivationCache.data.secondary_key_table[0], 16),
            std::span<const std::uint8_t>(gNpDrmActivationCache.data.secondary_key_table[4], 144))) {
        OPENSSL_cleanse(gNpDrmActivationCache.data.secondary_key_table, 256);
        LOG_ERROR("Failed to decrypt application RIF key2");
        return std::nullopt;
    }
    std::array<std::uint8_t, 16> derived_key{};
    if (drm_type != 0)
        std::memcpy(derived_key.data(), gNpDrmActivationCache.data.secondary_key_table[0], derived_key.size());
    OPENSSL_cleanse(gNpDrmActivationCache.data.secondary_key_table, 256);
    return derived_key;
}

template <size_t N>
static constexpr std::array<uint8_t, (N - 1) / 2> decode_hex(const char (&hex)[N]) {
    static_assert((N - 1) % 2 == 0);
    std::array<uint8_t, (N - 1) / 2> bytes{};
    const auto value = [](char digit) constexpr -> uint8_t {
        return digit >= '0' && digit <= '9' ? static_cast<uint8_t>(digit - '0')
            : digit >= 'a' && digit <= 'f'  ? static_cast<uint8_t>(digit - 'a' + 10)
                                            : static_cast<uint8_t>(digit - 'A' + 10);
    };
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8_t>((value(hex[i * 2]) << 4) | value(hex[i * 2 + 1]));
    return bytes;
}

static constexpr std::array<std::array<uint8_t, 0x100>, 3> rsa_moduli = { {
    decode_hex(
        "cb8da066d9d7d6ce4115148d8fb6011808324e16887ef08164ce072283f3e7b4"
        "ff61294bb7b5ee8f5a2f3d494809d4277475084778b380d925da88cf4b83c1ea"
        "0f34600dc087a4529380382bd281b2b1460aab1243f35944c9b1a1d8309e6dd2"
        "746d33c7a7d63db966487cb5524b07230eb9d6df2fcf0ca95d84180d41cb5d59"
        "0cd03a42f090818a21ed8fc4fa282223f243c72da950ab2a4c476a2beda7fba0"
        "caf83d6f426b7e20a6410a4634a5c47959ac3016b8ae252217e6437d80c1090a"
        "9a5f36237f50edf523faedb5516e54c42a610bb170a04ae4acb23dd3a3dbb03c"
        "7a06e0084e2760cd864b022c720f4768c293f098ee54132d1b64fa36a5e3cc9c"),
    decode_hex(
        "077572fa0a5f436331f3ed732cf4d7b31f310de1cc64eff36a05f2c43aee7b1c"
        "0b870862468af63d0cb8619fc70444a619fac8bccf79a8bf36b9ea12295f8a13"
        "99c256ea3f604cff7e21ab33ebd200f850eab611fdf9dacac6761876dab1f817"
        "2740a37438e97386ebfc9c41b0934ff94b9588b21fd3c180b0171b2cecb952e8"
        "d5bd2aa92fa610af6b13f0b7a1593c186d239f7ffc1e361e48f140bfc9b91d5c"
        "51c4b06b9ae0018f1775c644ee3c21707428144c75953851bbe9a3790f735aa4"
        "d0e82ad7dd8b2a3616f2b5eb8948916b635b9a992be465c1d3751b362c6d8cf9"
        "bf625d14a83847907894b6e412102fc3ab41d0642e48c5ad87e45c57ae7c348f"),
    decode_hex(
        "f360a72804320fa93b551cffb41e50262d242c1e84593ccda75946f0c4d752e5"
        "3435e65c89c1b2e60bd4cfbf5ce2a967bfb895432c8549202782db397c0bfeeb"
        "81a775d794e06902a8faa8995e37bb68806475f70da89d5c603cabda6353b68a"
        "566344736145f4b589c69eda0702c5f84c4b813c2e429e8b22e00208329b0366"
        "b30da72d612b213e17e509ec81653e713b6f87ee9cffeab3e0770c8ff01449ba"
        "ed5547f592751ebcf7897fb97a1555c79eb3fc6f751779715cb45fd57e2d5967"
        "a5e38b16d8cd3322d89d1bf7d2531c47ee2b3eb2cdd4e7a2ebcea8e39d6d4069"
        "d7fcb46735edb14a1790fc6fb996346b0776ab83458c8004e2c082b5d4b2e0a6"),
} };

static constexpr std::array<uint8_t, 20> ecdsa_public_x = {
    0x62, 0x27, 0xb0, 0x0a, 0x02, 0x85, 0x6f, 0xb0, 0x41, 0x08,
    0x87, 0x67, 0x19, 0xe0, 0xa0, 0x18, 0x32, 0x91, 0xee, 0xb9
};
static constexpr std::array<uint8_t, 20> ecdsa_public_y = {
    0x6e, 0x73, 0x6a, 0xbf, 0x81, 0xf7, 0x0e, 0xe9, 0x16, 0x1b,
    0x0d, 0xde, 0xb0, 0x26, 0x76, 0x1a, 0xff, 0x7b, 0xc8, 0x5b
};

static std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> make_rsa_public_key(const std::array<uint8_t, 0x100> &modulus_bytes) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
    Bn modulus(BN_lebin2bn(modulus_bytes.data(), static_cast<int>(modulus_bytes.size()), nullptr), BN_free);
    Bn exponent(BN_new(), BN_free);
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    if (!modulus || !exponent || !builder || !context || BN_num_bits(modulus.get()) != 2048
        || !BN_is_odd(modulus.get()) || BN_set_word(exponent.get(), 65537) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulus.get()) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponent.get()) != 1
        || EVP_PKEY_fromdata_init(context.get()) != 1)
        return key;

    std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    EVP_PKEY *raw_key = nullptr;
    if (!params || EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return key;
    key.reset(raw_key);
    return key;
}

bool verify_rsa_sha256(std::span<const uint8_t> signed_data,
    std::span<const uint8_t, 0x100> signature, RsaKey key_type) {
    const auto key_index = static_cast<size_t>(key_type);
    if (key_index >= rsa_moduli.size())
        return false;

    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest{};
    if (!SHA256(signed_data.data(), signed_data.size(), digest.data()))
        return false;

    auto key = make_rsa_public_key(rsa_moduli[key_index]);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        key ? EVP_PKEY_CTX_new(key.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    return context
        && EVP_PKEY_verify_init(context.get()) == 1
        && EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) == 1
        && EVP_PKEY_CTX_set_signature_md(context.get(), EVP_sha256()) == 1
        && EVP_PKEY_verify(context.get(), signature.data(), signature.size(), digest.data(), digest.size()) == 1;
}

bool verify_ecdsa_sha1(std::span<const uint8_t> signed_data,
    std::span<const uint8_t, 0x28> signature_bytes) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
    using EcGroup = std::unique_ptr<EC_GROUP, decltype(&EC_GROUP_free)>;
    using EcPoint = std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)>;
    using EcKey = std::unique_ptr<EC_KEY, decltype(&EC_KEY_free)>;
    using EcdsaSignature = std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)>;

    std::array<uint8_t, SHA_DIGEST_LENGTH> digest{};
    if (!SHA1(signed_data.data(), signed_data.size(), digest.data())) {
        LOG_ERROR("SHA1 computation failed");
        return false;
    }
    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> context(BN_CTX_new(), BN_CTX_free);
    Bn prime(BN_bin2bn(gNpDrmActivationKeyMaterial.prime, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.prime)), nullptr), BN_free);
    Bn coefficient_a(BN_bin2bn(gNpDrmActivationKeyMaterial.coefficientA, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.coefficientA)), nullptr), BN_free);
    Bn coefficient_b(BN_bin2bn(gNpDrmActivationKeyMaterial.coefficientB, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.coefficientB)), nullptr), BN_free);
    Bn order(BN_bin2bn(gNpDrmActivationKeyMaterial.order, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.order)), nullptr), BN_free);
    Bn base_x(BN_bin2bn(gNpDrmActivationKeyMaterial.baseX, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.baseX)), nullptr), BN_free);
    Bn base_y(BN_bin2bn(gNpDrmActivationKeyMaterial.baseY, static_cast<int>(sizeof(gNpDrmActivationKeyMaterial.baseY)), nullptr), BN_free);
    Bn public_x(BN_bin2bn(ecdsa_public_x.data(), static_cast<int>(ecdsa_public_x.size()), nullptr), BN_free);
    Bn public_y(BN_bin2bn(ecdsa_public_y.data(), static_cast<int>(ecdsa_public_y.size()), nullptr), BN_free);
    Bn cofactor(BN_new(), BN_free);
    if (!context || !prime || !coefficient_a || !coefficient_b || !order || !base_x || !base_y
        || !public_x || !public_y || !cofactor || BN_one(cofactor.get()) != 1) {
        LOG_ERROR("Failed to initialize BIGNUMs for ECDSA verification");
        return false;
    }
    EcGroup group(EC_GROUP_new_curve_GFp(prime.get(), coefficient_a.get(), coefficient_b.get(), context.get()), EC_GROUP_free);
    EcPoint generator(group ? EC_POINT_new(group.get()) : nullptr, EC_POINT_free);
    EcPoint public_key(group ? EC_POINT_new(group.get()) : nullptr, EC_POINT_free);
    if (!group || !generator || !public_key
        || EC_POINT_set_affine_coordinates(group.get(), generator.get(), base_x.get(), base_y.get(), context.get()) != 1
        || EC_GROUP_set_generator(group.get(), generator.get(), order.get(), cofactor.get()) != 1
        || EC_POINT_set_affine_coordinates(group.get(), public_key.get(), public_x.get(), public_y.get(), context.get()) != 1
        || EC_POINT_is_on_curve(group.get(), public_key.get(), context.get()) != 1) {
        LOG_ERROR("Failed to initialize EC points for ECDSA verification");
        return false;
    }

    EcKey key(EC_KEY_new(), EC_KEY_free);
    EcdsaSignature signature(ECDSA_SIG_new(), ECDSA_SIG_free);
    Bn r(BN_bin2bn(signature_bytes.data(), 20, nullptr), BN_free);
    Bn s(BN_bin2bn(signature_bytes.data() + 20, 20, nullptr), BN_free);
    if (!key || !signature || !r || !s || EC_KEY_set_group(key.get(), group.get()) != 1
        || EC_KEY_set_public_key(key.get(), public_key.get()) != 1
        || ECDSA_SIG_set0(signature.get(), r.release(), s.release()) != 1) {
        LOG_ERROR("Failed to initialize ECDSA key or signature");
        return false;
    }

    return ECDSA_do_verify(digest.data(), static_cast<int>(digest.size()), signature.get(), key.get()) == 1;
}

static bool verify_activation_rsa_signature(const SceNpDrmActivationData &data) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(&data);
    return verify_rsa_sha256(
        std::span<const uint8_t>(bytes, offsetof(SceNpDrmActivationData, rsa_signature)),
        std::span<const uint8_t, 0x100>(data.rsa_signature), RsaKey::Vita);
}

static bool verify_activation_ecdsa_signature(const SceNpDrmActivationData &data) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(&data);
    return verify_ecdsa_sha1(
        std::span<const uint8_t>(bytes, offsetof(SceNpDrmActivationData, ecdsa_signature)),
        std::span<const uint8_t, 0x28>(data.ecdsa_signature));
}

static fs::path act_dat_path(const fs::path &vita_fs_path) {
    return vita_fs_path / "tm0" / "npdrm" / "act.dat";
}

static bool load_open_psid(const fs::path &vita_fs_path, SceKernelOpenPsId &open_psid) {
    try {
        const auto saved_open_psid = pfsmgr::get_or_create_open_psid(vita_fs_path / "ux0");
        std::copy(saved_open_psid.begin(), saved_open_psid.end(), open_psid.id);
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot load current NPDRM OpenPSID: {}", error.what());
        return false;
    }
    return true;
}

static bool write_empty_act_dat(const fs::path &path) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        LOG_ERROR("Cannot create NPDRM activation file '{}'", path);
        return false;
    }

    const SceNpDrmActivationData empty{};
    file.write(reinterpret_cast<const char *>(&empty), sizeof(empty));
    file.flush();
    if (!file) {
        LOG_ERROR("Cannot initialize NPDRM activation file '{}'", path);
        return false;
    }
    return true;
}

static bool initialize_activation_locked(const fs::path &vita_fs_path,
    const std::uint64_t account_id, const int console_product_code,
    const std::uint16_t console_product_sub_code) {
    gNpDrmActivationCache = {};
    gNpDrmActivationPath = vita_fs_path;
    gNpDrmActivationValid = false;
    gNpDrmOpenPsId = {};
    if (!load_open_psid(vita_fs_path, gNpDrmOpenPsId))
        return false;
    if (!load_activation_key_material())
        return false;

    pfsmgr::ConsoleId consoleId{};
    try {
        consoleId = pfsmgr::get_or_create_console_id(vita_fs_path / "ux0", console_product_code, console_product_sub_code);
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot load current NPDRM Console ID: {}", error.what());
        return false;
    }
    const auto encrypt_result = NpDrmAesEncrypt(&gNpDrmActivationKeyMaterial,
        sizeof(gNpDrmActivationKeyMaterial.activationKey), &consoleId, nullptr);
    OPENSSL_cleanse(consoleId.bytes.data(), consoleId.bytes.size());

    const auto path = act_dat_path(vita_fs_path);
    std::error_code fs_error;
    fs::create_directories(path.parent_path(), fs_error);
    if (fs_error) {
        LOG_ERROR("Cannot create NPDRM activation directory '{}': {}", path.parent_path(), fs_error.message());
        return false;
    }

    const bool exists = fs::exists(path, fs_error);
    if (fs_error) {
        LOG_ERROR("Cannot inspect NPDRM activation file '{}': {}", path, fs_error.message());
        return false;
    }
    if (!exists) {
        if (!write_empty_act_dat(path))
            return false;
        return true;
    }
    if (!account_id) {
        gNpDrmActivationCache = {};
        return true;
    }

    if (!fs::is_regular_file(path, fs_error) || fs_error) {
        if (fs_error)
            LOG_ERROR("Cannot inspect NPDRM activation file '{}': {}", path, fs_error.message());
        else
            LOG_ERROR("NPDRM activation path is not a regular file: '{}'", path);
        return false;
    }
    SceNpDrmActivationData loaded{};
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        LOG_ERROR("Cannot open NPDRM activation file '{}'", path);
        return false;
    }
    file.read(reinterpret_cast<char *>(&loaded), sizeof(loaded));
    if (file.gcount() == 0 && file.eof() && !file.bad()) {
        gNpDrmActivationCache = {};
        return true;
    }
    if (file.gcount() != static_cast<std::streamsize>(sizeof(loaded)) || file.peek() != std::char_traits<char>::eof()) {
        LOG_ERROR("NPDRM activation file '{}' does not have the expected size of 4152 bytes", path);
        return false;
    }
    const auto *loaded_bytes = reinterpret_cast<const std::uint8_t *>(&loaded);
    if (std::all_of(loaded_bytes, loaded_bytes + sizeof(loaded), [](std::uint8_t byte) { return byte == 0; })) {
        gNpDrmActivationCache = {};
        return true;
    }
    if (!verify_act_dat_signature(loaded)) {
        gNpDrmActivationCache = {};
        return false;
    }
    if (loaded.account_id != account_id) {
        gNpDrmActivationCache = {};
        return true;
    }
    if (byte_swap(static_cast<std::uint32_t>(loaded.version)) > 1) {
        if (std::memcmp(gNpDrmOpenPsId.id, loaded.openpsid, sizeof(gNpDrmOpenPsId.id)) != 0) {
            gNpDrmActivationCache = {};
            LOG_ERROR("NPDRM activation OpenPSID does not match the current OpenPSID");
            return true;
        }
    }
    if (NpDrmAesDecrypt(loaded.primary_key_table, sizeof(loaded.primary_key_table),
            gNpDrmActivationKeyMaterial.activationKey, nullptr)) {
        gNpDrmActivationCache = {};
        LOG_ERROR("Cannot decrypt NPDRM activation primary key table");
        return false;
    }

    gNpDrmActivationCache.data = loaded;
    gNpDrmActivationValid = true;
    return true;
}

bool initialize_activation(const std::filesystem::path &vita_fs_path,
    const std::uint64_t account_id, const int console_product_code,
    const std::uint16_t console_product_sub_code) {
    const std::lock_guard lock(activation_data_mutex);
    return initialize_activation_locked(vita_fs_path, account_id, console_product_code, console_product_sub_code);
}

bool activation_valid(const std::filesystem::path &vita_fs_path) {
    const std::lock_guard lock(activation_data_mutex);
    return gNpDrmActivationPath == vita_fs_path && gNpDrmActivationValid;
}

bool rif_requires_activation(const SceNpDrmLicense &license) {
    const auto license_flags = byte_swap(license.license_flags);
    const auto drm_type = static_cast<std::uint16_t>(license_flags & 0xFF);
    return drm_type != 0 && drm_type != 13 && !(license_flags & 0x400);
}

static std::string signature_to_hex(std::span<const std::uint8_t> signature) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(signature.size() * 2);
    for (const auto byte : signature) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 0x0F]);
    }
    return hex;
}

bool verify_act_dat_signature(const SceNpDrmActivationData &data) {
    if (!load_activation_key_material())
        return false;
    if (!verify_activation_ecdsa_signature(data)) {
        LOG_ERROR("NPDRM activation ECDSA signature is invalid (signature=0x{})",
            signature_to_hex(std::span<const std::uint8_t>(data.ecdsa_signature)));
        return false;
    }
    if (byte_swap(static_cast<std::uint32_t>(data.version)) > 1 && !verify_activation_rsa_signature(data)) {
        LOG_ERROR("NPDRM activation RSA signature is invalid (signature=0x{})",
            signature_to_hex(std::span<const std::uint8_t>(data.rsa_signature)));
        return false;
    }
    return true;
}

} // namespace npdrm

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <packages/authmgr.h>

#include <util/bytes.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string_view>

namespace authmgr {
constexpr size_t max_ekc_size = 0x100;
constexpr size_t max_bind_data_size = 0x1000;

constexpr std::array<std::array<uint8_t, 16>, 3> ekc_keys{ {
    { 0xF8, 0x55, 0x7C, 0x1E, 0x5F, 0x0B, 0x5A, 0x87, 0x1E, 0x88, 0xE3, 0x97, 0x07, 0xB6, 0xEA, 0x47 },
    { 0xE5, 0x46, 0xFC, 0x0A, 0xB7, 0x0E, 0xE7, 0x29, 0x40, 0x54, 0xD9, 0x82, 0x45, 0x2B, 0xC7, 0x3F },
    { 0x4B, 0x9D, 0x45, 0x2B, 0xCA, 0x18, 0x38, 0xF6, 0x46, 0xB1, 0xB3, 0xDD, 0x49, 0x23, 0x10, 0x7B },
} };

constexpr std::array<uint8_t, 16> bind_data_hmac_key{
    0x90, 0x1A, 0x84, 0xFB, 0x13, 0xA7, 0x44, 0xA3, 0x78, 0xC5, 0x01, 0x8A, 0x60, 0xF5, 0x8C, 0x22
};

bool decrypt_aes(const EVP_CIPHER *cipher, uint8_t *buffer, size_t size, const uint8_t *key, const uint8_t *iv = nullptr) {
    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context || EVP_DecryptInit_ex(context.get(), cipher, nullptr, key, iv) != 1
        || EVP_CIPHER_CTX_set_padding(context.get(), 0) != 1)
        return false;

    int decrypted_size = 0;
    int final_size = 0;
    return EVP_DecryptUpdate(context.get(), buffer, &decrypted_size, buffer, static_cast<int>(size)) == 1
        && decrypted_size == static_cast<int>(size)
        && EVP_DecryptFinal_ex(context.get(), buffer + decrypted_size, &final_size) == 1
        && final_size == 0;
}

template <size_t Size>
struct SensitiveBuffer {
    std::array<uint8_t, Size> bytes{};
    ~SensitiveBuffer() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

static bool decrypt_bind_data_buffer(uint8_t *data, const size_t data_size, const uint8_t *seed,
    const size_t seed_size) {
    if (data == nullptr || data_size == 0 || data_size > max_bind_data_size || (data_size & 0x0F)
        || seed == nullptr || seed_size == 0 || seed_size > max_bind_data_size || (seed_size & 0x0F))
        return false;

    SensitiveBuffer<EVP_MAX_MD_SIZE> derived_key_and_iv{};
    unsigned int digest_size = 0;
    return HMAC(EVP_sha256(), bind_data_hmac_key.data(), static_cast<int>(bind_data_hmac_key.size()),
               seed, seed_size, derived_key_and_iv.bytes.data(), &digest_size)
        && digest_size == 32
        && decrypt_aes(EVP_aes_128_cbc(), data, data_size, derived_key_and_iv.bytes.data(),
            derived_key_and_iv.bytes.data() + 16);
}

bool decrypt_bind_data(const std::span<uint8_t> data, const std::span<const uint8_t> seed) {
    return decrypt_bind_data_buffer(data.data(), data.size(), seed.data(), seed.size());
}

bool decrypt_ekc(const std::span<uint8_t> data, const uint32_t key_index) {
    if (data.empty() || data.size() > max_ekc_size || (data.size() & 0x0F) || key_index >= ekc_keys.size())
        return false;
    return decrypt_aes(EVP_aes_128_ecb(), data.data(), data.size(), ekc_keys[key_index].data());
}

static uint16_t rif_drm_type(const SceNpDrmLicense &license) {
    return static_cast<uint16_t>(byte_swap(license.license_flags) & 0xFF);
}

ApplicationLicenseStatus resolve_application_license(const fs::path &vita_fs_path, const std::string &title_id,
    const std::string &content_id, ApplicationLicenseInfo &info) {
    info = {};
    if (title_id.empty() || content_id.empty())
        return ApplicationLicenseStatus::NotFound;

    std::optional<fs::path> license_path;
    for (const auto device : { "ux0", "pd0" }) {
        license_path = find_license_for_content_id(vita_fs_path / device / "license/app" / title_id, content_id);
        if (license_path)
            break;
    }
    if (!license_path)
        return ApplicationLicenseStatus::NotFound;

    SceNpDrmLicense license{};
    if (!open_license(*license_path, license)) {
        LOG_ERROR("Cannot read application RIF '{}'", *license_path);
        return ApplicationLicenseStatus::Invalid;
    }
    const auto content_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
    if (std::string_view(std::begin(license.content_id), content_end) != content_id) {
        LOG_ERROR("Application RIF '{}' does not match content ID '{}'", *license_path, content_id);
        return ApplicationLicenseStatus::Invalid;
    }

    info.file = *license_path;
    if (is_no_npdrm_fake_aid(license.account_id)) {
        std::array<uint8_t, 16> key{};
        std::copy(std::begin(license.key1), std::end(license.key1), key.begin());
        info.key = key;
    } else {
        const auto drm_type = rif_drm_type(license);
        if (npdrm::rif_requires_activation(license) && !npdrm::activation_valid(vita_fs_path)) {
            return ApplicationLicenseStatus::ActivationUnavailable;
        }
        info.key = npdrm::derive_native_rif_key(license);
        if (!info.key) {
            LOG_ERROR("Cannot derive AuthMgr klicensee for application '{}'", title_id);
            info = {};
            return ApplicationLicenseStatus::Invalid;
        }
    }
    return ApplicationLicenseStatus::Ready;
}

} // namespace authmgr

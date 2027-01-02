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

/**
 * @file pkg.cpp
 * @brief PlayStation Vita software package (`.pkg`) handling
 */

#include <openssl/evp.h>

#include <io/functions.h>

#include <config/state.h>
#include <emuenv/state.h>

#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <packages/sce_types.h>
#include <packages/sfo.h>
#include <pfsmgr/functions.h>

#include <util/bytes.h>
#include <util/fs.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <limits>
#include <memory>
#ifndef _WIN32
#include <sys/types.h>
#endif

// Credits to mmozeiko https://github.com/mmozeiko/pkg2zip

static void ctr_init(uint8_t *counter, const uint8_t *iv, uint64_t n) {
    for (int i = 15; i >= 0; i--) {
        n = n + iv[i];
        counter[i] = static_cast<uint8_t>(n);
        n >>= 8;
    }
}

bool init_pkg_crypto_context(PkgCryptoContext &context, const uint8_t *initial_vector, uint32_t key_type) {
    if (!initial_vector)
        return false;

    const uint8_t *package_key = nullptr;
    switch (key_type) {
    case 2:
        package_key = pkg_vita_2;
        break;
    case 3:
        package_key = pkg_vita_3;
        break;
    case 4:
        package_key = pkg_vita_4;
        break;
    default:
        return false;
    }

    EVP_CIPHER_CTX *cipher_context = EVP_CIPHER_CTX_new();
    EVP_CIPHER *cipher = EVP_CIPHER_fetch(nullptr, "AES-128-ECB", nullptr);
    if (!cipher_context || !cipher) {
        EVP_CIPHER_CTX_free(cipher_context);
        EVP_CIPHER_free(cipher);
        return false;
    }

    std::array<uint8_t, 16> derived_key{};
    int written = 0;
    int final_written = 0;
    const bool success = EVP_EncryptInit_ex(cipher_context, cipher, nullptr, package_key, nullptr) == 1
        && EVP_CIPHER_CTX_set_padding(cipher_context, 0) == 1
        && EVP_EncryptUpdate(cipher_context, derived_key.data(), &written, initial_vector, 16) == 1
        && EVP_EncryptFinal_ex(cipher_context, derived_key.data() + written, &final_written) == 1
        && written + final_written == static_cast<int>(derived_key.size());

    EVP_CIPHER_CTX_free(cipher_context);
    EVP_CIPHER_free(cipher);
    if (!success)
        return false;

    context.key = derived_key;
    std::copy_n(initial_vector, context.initial_vector.size(), context.initial_vector.begin());
    return true;
}

bool decrypt_pkg_data(const PkgCryptoContext &context, uint64_t block_offset, std::span<uint8_t> data) {
    if (data.empty())
        return true;
    if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        return false;

    std::array<uint8_t, 16> counter{};
    ctr_init(counter.data(), context.initial_vector.data(), block_offset);

    EVP_CIPHER_CTX *cipher_context = EVP_CIPHER_CTX_new();
    EVP_CIPHER *cipher = EVP_CIPHER_fetch(nullptr, "AES-128-CTR", nullptr);
    if (!cipher_context || !cipher) {
        EVP_CIPHER_CTX_free(cipher_context);
        EVP_CIPHER_free(cipher);
        return false;
    }

    int written = 0;
    int final_written = 0;
    const bool success = EVP_DecryptInit_ex(cipher_context, cipher, nullptr, context.key.data(), counter.data()) == 1
        && EVP_CIPHER_CTX_set_padding(cipher_context, 0) == 1
        && EVP_DecryptUpdate(cipher_context, data.data(), &written, data.data(), static_cast<int>(data.size())) == 1
        && EVP_DecryptFinal_ex(cipher_context, data.data() + written, &final_written) == 1
        && written + final_written == static_cast<int>(data.size());

    EVP_CIPHER_CTX_free(cipher_context);
    EVP_CIPHER_free(cipher);
    return success;
}

static bool get_pkg_size(FILE *infile, uint64_t &size) {
#ifdef _WIN32
    if (_fseeki64(infile, 0, SEEK_END) != 0)
        return false;
    const auto end = _ftelli64(infile);
    if (end < 0 || _fseeki64(infile, 0, SEEK_SET) != 0)
        return false;
#else
    if (fseeko(infile, 0, SEEK_END) != 0)
        return false;
    const auto end = ftello(infile);
    if (end < 0 || fseeko(infile, 0, SEEK_SET) != 0)
        return false;
#endif
    size = static_cast<uint64_t>(end);
    return true;
}

static bool seek_pkg_offset(FILE *infile, uint64_t offset) {
#ifdef _WIN32
    if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return false;
    return _fseeki64(infile, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
    if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
        return false;
    return fseeko(infile, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

static bool write_pkg_range(FILE *infile, const fs::path &destination, uint64_t offset, uint64_t size) {
    if (!seek_pkg_offset(infile, offset)) {
        LOG_ERROR("Cannot seek to PKG offset 0x{:X} for '{}'", offset, destination);
        return false;
    }
    std::ofstream output(destination, std::ios::binary);
    if (!output) {
        LOG_ERROR("Cannot create PKG metadata file '{}'", destination);
        return false;
    }
    std::array<char, 0x10000> buffer{};
    while (size != 0) {
        const auto count = static_cast<size_t>(std::min<uint64_t>(size, buffer.size()));
        if (fread(buffer.data(), 1, count, infile) != count) {
            LOG_ERROR("Cannot read PKG data for '{}'", destination);
            return false;
        }
        output.write(buffer.data(), static_cast<std::streamsize>(count));
        if (!output) {
            LOG_ERROR("Cannot write PKG metadata file '{}'", destination);
            return false;
        }
        size -= count;
    }
    return true;
}

static bool write_pkg_metadata(FILE *infile, const fs::path &install_path, uint64_t pkg_size,
    uint64_t data_offset, uint64_t data_size, uint32_t items_size) {
    if (data_offset > pkg_size || items_size > pkg_size - data_offset || data_size > pkg_size - data_offset) {
        LOG_ERROR("Invalid PKG metadata ranges for '{}'", install_path);
        return false;
    }
    const auto package_path = install_path / "sce_sys" / "package";
    std::error_code error;
    fs::create_directories(package_path, error);
    if (error) {
        LOG_ERROR("Cannot create PKG metadata directory '{}': {}", package_path, error.message());
        return false;
    }

    const uint64_t head_size = data_offset + items_size;
    const uint64_t tail_offset = data_offset + data_size;
    if (tail_offset > pkg_size) {
        LOG_ERROR("Invalid PKG tail offset for '{}'", install_path);
        return false;
    }
    if (!write_pkg_range(infile, package_path / "head.bin", 0, head_size)
        || !write_pkg_range(infile, package_path / "tail.bin", tail_offset, pkg_size - tail_offset))
        return false;

    std::ofstream stat_file(package_path / "stat.bin", std::ios::binary);
    const std::array<uint8_t, 768> stat{};
    if (!stat_file || !stat_file.write(reinterpret_cast<const char *>(stat.data()), stat.size())) {
        LOG_ERROR("Cannot create PKG stat file in '{}'", package_path);
        return false;
    }
    return true;
}

static bool read_pkg_content_type(FILE *infile, const PkgHeader &pkg_header, uint32_t &content_type) {
    uint64_t info_offset = byte_swap(pkg_header.info_offset);
    const auto info_count = byte_swap(pkg_header.info_count);
    for (uint32_t i = 0; i < info_count; i++) {
        uint32_t block[4]{};
        if (!seek_pkg_offset(infile, info_offset) || fread(block, sizeof(block), 1, infile) != 1)
            return false;
        const auto block_type = byte_swap(block[0]);
        const auto block_size = byte_swap(block[1]);
        if (block_type == 2) {
            content_type = byte_swap(block[2]);
            return true;
        }
        info_offset += 2 * sizeof(uint32_t) + block_size;
    }
    return false;
}

bool install_nonpdrm_license(EmuEnvState &emuenv, const fs::path &drmlicpath, const fs::path &title_path) {
    SceNpDrmLicense license{};
    std::ifstream input(drmlicpath, std::ios::binary);
    if (!input.read(reinterpret_cast<char *>(&license), sizeof(license)) || input.peek() != std::char_traits<char>::eof()) {
        LOG_ERROR("Cannot read valid license '{}'", drmlicpath);
        return false;
    }
    input.close();
    const auto end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
    const std::string content_id(std::begin(license.content_id), end);
    const auto parent = title_path.parent_path();
    const bool theme = parent.filename() == "theme";
    const auto theme_directory_name = fs_utils::path_to_utf8(title_path.filename());
    const bool valid_content_id = content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-'
        && std::all_of(content_id.begin(), content_id.end(), [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
           });
    const auto canonical_theme_directory = valid_content_id ? content_id.substr(7, 9) + "-" + content_id.substr(20) : std::string{};
    const bool addcont = parent.parent_path().filename() == "addcont";
    if (!valid_content_id
        || (theme && theme_directory_name != canonical_theme_directory)
        || (addcont && (parent.filename() != content_id.substr(7, 9) || title_path.filename() != content_id.substr(20)))
        || (!theme && !addcont && title_path.filename() != content_id.substr(7, 9))) {
        LOG_ERROR("License '{}' does not match installed content '{}'", drmlicpath, title_path);
        return false;
    }
    const auto mode = theme ? pfsmgr::Mode::ThemeData : addcont ? pfsmgr::Mode::AcidDirectory
                                                                : pfsmgr::Mode::GameData;
    try {
        const auto files_db = title_path / "sce_pfs" / "files.db";
        const auto unicv_db = title_path / "sce_pfs" / "unicv.db";
        const bool has_files = fs::exists(fs::symlink_status(files_db));
        const bool has_unicv = fs::exists(fs::symlink_status(unicv_db));
        if (has_files != has_unicv) {
            LOG_ERROR("Cannot authenticate installed PFS '{}': incomplete PFS databases", title_path);
            return false;
        }
        if (has_files) {
            pfsmgr::AesKey key{};
            std::copy(std::begin(license.key1), std::end(license.key1), key.begin());
            pfsmgr::Layer layer(title_path, key, pfsmgr::make_key_material(), mode);
        }
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot authenticate installed PFS '{}': {}", title_path, error.what());
        return false;
    }
    const auto license_root = emuenv.vita_fs_path / "ux0/license";
    const auto license_directory = theme
        ? license_root / "theme" / canonical_theme_directory
        : addcont ? license_root / "addcont" / content_id.substr(7, 9) / content_id.substr(20)
                  : license_root / "app" / content_id.substr(7, 9);
    return copy_license(emuenv, drmlicpath, license_directory);
}

bool install_pkg(const fs::path &pkg_path, EmuEnvState &emuenv, std::string &p_zRIF,
    const std::function<void(float)> &progress_callback, bool create_appmeta_on_install) {
    FILE *infile = FOPEN(pkg_path.c_str(), "rb");
    if (!infile) {
        LOG_CRITICAL("Failed to load pkg file in path: {}", fs_utils::path_to_utf8(pkg_path));
        return false;
    }

    std::unique_ptr<FILE, decltype(&fclose)> infile_guard(infile, &fclose);
    uint64_t pkg_size = 0;
    if (!get_pkg_size(infile, pkg_size)) {
        LOG_ERROR("Cannot determine PKG file size for '{}'", pkg_path);
        return false;
    }

    // a failed read must not stop the following seeks
    const auto read_at = [&infile](uint64_t offset, void *dst, size_t size) {
        return seek_pkg_offset(infile, offset) && fread(dst, 1, size, infile) == size;
    };

    PkgHeader pkg_header;
    PkgExtHeader ext_header;
    if (!read_at(0, &pkg_header, sizeof(PkgHeader)) || !read_at(sizeof(PkgHeader), &ext_header, sizeof(PkgExtHeader))) {
        LOG_ERROR("Cannot read PKG headers from '{}'", pkg_path);
        return false;
    }

    if (progress_callback)
        progress_callback(0);

    if (byte_swap(pkg_header.magic) != 0x7F504b47 && byte_swap(ext_header.magic) != 0x7F657874) {
        LOG_ERROR("Not a valid pkg file!");
        return false;
    }

    if (pkg_size < byte_swap(pkg_header.total_size)) {
        LOG_ERROR("The pkg file is too small");
        return false;
    }

    if (pkg_size < byte_swap(pkg_header.data_offset) + byte_swap(pkg_header.file_count) * 32) {
        LOG_ERROR("The pkg file is too small");
        return false;
    }

    uint32_t info_offset = byte_swap(pkg_header.info_offset);
    uint32_t content_type = 0;
    uint32_t sfo_offset = 0;
    uint32_t sfo_size = 0;
    uint32_t items_offset = 0;
    uint32_t items_size = 0;

    for (uint32_t i = 0; i < byte_swap(pkg_header.info_count); i++) {
        uint32_t block[4];
        if (!read_at(info_offset, block, sizeof(block))) {
            LOG_ERROR("Cannot read PKG information block from '{}'", pkg_path);
            return false;
        }

        auto type = byte_swap(block[0]);
        auto size = byte_swap(block[1]);

        switch (type) {
        case 2:
            content_type = byte_swap(block[2]);
            break;
        case 13:
            items_offset = byte_swap(block[2]);
            items_size = byte_swap(block[3]);
            break;
        case 14:
            sfo_offset = byte_swap(block[2]);
            sfo_size = byte_swap(block[3]);
            break;
        default:
            break;
        }

        info_offset += 2 * sizeof(uint32_t) + size;
    }

    PkgType type;

    switch (content_type) {
    case 0x15:
        type = PkgType::PKG_TYPE_VITA_APP;
        break;
    case 0x16:
        type = PkgType::PKG_TYPE_VITA_DLC;
        break;
    case 0x1F:
        type = PkgType::PKG_TYPE_VITA_THEME;
        break;
    default:
        LOG_ERROR("Unsupported content type: {}", content_type);
        return false;
        break;
    }

    auto key_type = byte_swap(ext_header.data_type2) & 7;

    uint8_t main_key[16];
    const uint8_t *pkg_vita_key = nullptr;
    switch (key_type) {
    case 2:
        pkg_vita_key = pkg_vita_2;
        break;
    case 3:
        pkg_vita_key = pkg_vita_3;
        break;
    case 4:
        pkg_vita_key = pkg_vita_4;
        break;
    default:
        LOG_ERROR("Unknown encryption key");
        return false;
        break;
    }

    EVP_CIPHER_CTX *cipher_ctx = EVP_CIPHER_CTX_new();
    EVP_CIPHER *cipher_CTR = EVP_CIPHER_fetch(nullptr, "AES-128-CTR", nullptr);
    EVP_CIPHER *cipher_ECB = EVP_CIPHER_fetch(nullptr, "AES-128-ECB", nullptr);
    int dec_len = 0;

    auto evp_cleanup = [&]() {
        EVP_CIPHER_CTX_free(cipher_ctx);
        EVP_CIPHER_free(cipher_CTR);
        EVP_CIPHER_free(cipher_ECB);
    };

    // get the main key
    EVP_EncryptInit_ex(cipher_ctx, cipher_ECB, nullptr, pkg_vita_key, nullptr);
    EVP_CIPHER_CTX_set_padding(cipher_ctx, 0);
    EVP_EncryptUpdate(cipher_ctx, main_key, &dec_len, pkg_header.pkg_data_iv, 0x10);
    EVP_EncryptFinal_ex(cipher_ctx, main_key + dec_len, &dec_len);

    std::vector<uint8_t> sfo_buffer(sfo_size);
    if (!read_at(sfo_offset, sfo_buffer.data(), sfo_buffer.size())) {
        LOG_ERROR("Failed to read param.sfo from {}", fs_utils::path_to_utf8(pkg_path));
        evp_cleanup();
        return false;
    }

    if (!sfo::get_param_info(emuenv.app_info, sfo_buffer, emuenv.cfg.sys_lang)) {
        LOG_ERROR("The param.sfo in {} is invalid, not installing it", fs_utils::path_to_utf8(pkg_path));
        evp_cleanup();
        return false;
    }

    const bool is_theme = type == PkgType::PKG_TYPE_VITA_THEME;
    const std::string &content_id = emuenv.app_info.app_content_id;
    const bool valid_addcont_content_id = content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-'
        && std::all_of(content_id.begin(), content_id.end(), [](unsigned char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
           });
    const auto content_title_id = valid_addcont_content_id ? content_id.substr(7, 9) : emuenv.app_info.app_title_id;
    const auto content_suffix = valid_addcont_content_id ? content_id.substr(20) : std::string{};
    if ((is_theme ? content_id.empty() : emuenv.app_info.app_title_id.empty())
        || ((type == PkgType::PKG_TYPE_VITA_DLC || is_theme) && !valid_addcont_content_id)) {
        LOG_ERROR("The param.sfo in {} has no usable title or content ID, not installing it", fs_utils::path_to_utf8(pkg_path));
        evp_cleanup();
        return false;
    }

    if (type == PkgType::PKG_TYPE_VITA_APP && emuenv.app_info.app_category.starts_with("gp")) {
        type = PkgType::PKG_TYPE_VITA_PATCH;
    }

    std::array<uint8_t, 512> license_bytes{};
    if (p_zRIF.empty()) {
        LOG_ERROR("A license is required to install PKG '{}'", pkg_path);
        evp_cleanup();
        return false;
    }
    if (!decode_zrif(p_zRIF, license_bytes)) {
        LOG_ERROR("Invalid zRIF provided for PKG '{}'", pkg_path);
        evp_cleanup();
        return false;
    }
    if (type != PkgType::PKG_TYPE_VITA_PATCH) {
        const auto license_id_start = license_bytes.begin() + 0x10;
        const auto license_id_end = std::find(license_id_start, license_bytes.begin() + 0x40, '\0');
        const std::string license_content_id(license_id_start, license_id_end);
        if (license_content_id != content_id) {
            LOG_ERROR("License content ID '{}' does not match PKG content ID '{}'", license_content_id, content_id);
            evp_cleanup();
            return false;
        }
    }

    const auto ux0 = emuenv.vita_fs_path / "ux0";
    const auto license_root = ux0 / "license";
    fs::path path;
    fs::path license_directory;
    switch (type) {
    case PkgType::PKG_TYPE_VITA_APP:
        path = ux0 / "app" / emuenv.app_info.app_title_id;
        license_directory = license_root / "app" / emuenv.app_info.app_title_id;
        if (fs::exists(path)) {
            std::error_code error;
            fs_utils::remove_tree(path, error);
            if (error) {
                LOG_ERROR("Failed to remove {}: {}", path, error.message());
                evp_cleanup();
                return false;
            }
        }
        emuenv.app_info.app_title += " (App)";
        break;
    case PkgType::PKG_TYPE_VITA_DLC:
        path = ux0 / "addcont" / content_title_id / content_suffix;
        license_directory = license_root / "addcont" / content_title_id / content_suffix;
        emuenv.app_info.app_title += " (DLC)";
        break;
    case PkgType::PKG_TYPE_VITA_PATCH:
        path = ux0 / "patch" / emuenv.app_info.app_title_id;
        license_directory = license_root / "app" / emuenv.app_info.app_title_id;
        emuenv.app_info.app_title += " (Update)";
        break;
    case PkgType::PKG_TYPE_VITA_THEME:
        path = ux0 / "theme" / (content_title_id + "-" + content_suffix);
        license_directory = license_root / "theme" / (content_title_id + "-" + content_suffix);
        emuenv.app_info.app_category = "theme";
        emuenv.app_info.app_title += " (Theme)";
        break;
    }

    auto decrypt_aes_ctr = [&](uint32_t offset, unsigned char *data, size_t size) {
        uint8_t counter[0x10];
        ctr_init(counter, pkg_header.pkg_data_iv, offset);
        EVP_DecryptInit_ex(cipher_ctx, cipher_CTR, nullptr, main_key, counter);
        EVP_CIPHER_CTX_set_padding(cipher_ctx, 0);
        EVP_DecryptUpdate(cipher_ctx, data, &dec_len, data, size);
        EVP_DecryptFinal_ex(cipher_ctx, data + dec_len, &dec_len);
    };

    std::vector<uint8_t> buffer(0x10000);
    const auto file_count = byte_swap(pkg_header.file_count);
    for (uint32_t i = 0; i < file_count; i++) {
        PkgEntry entry;
        uint64_t file_offset = items_offset + i * 32;
        if (!read_at(byte_swap(pkg_header.data_offset) + file_offset, &entry, sizeof(PkgEntry))) {
            LOG_ERROR("Cannot read PKG entry {} from '{}'", i, pkg_path);
            evp_cleanup();
            return false;
        }

        decrypt_aes_ctr(file_offset / 16, reinterpret_cast<unsigned char *>(&entry), sizeof(PkgEntry));

        if (pkg_size < byte_swap(pkg_header.data_offset) + byte_swap(entry.name_offset) + byte_swap(entry.name_size) || pkg_size < byte_swap(pkg_header.data_offset) + byte_swap(entry.data_offset) + byte_swap(entry.data_size)) {
            LOG_ERROR("The pkg file size is too small, possibly corrupted");
            evp_cleanup();
            return false;
        }
        std::vector<unsigned char> name(byte_swap(entry.name_size));
        if (!read_at(byte_swap(pkg_header.data_offset) + byte_swap(entry.name_offset), name.data(), byte_swap(entry.name_size))) {
            LOG_ERROR("Cannot read PKG entry name {} from '{}'", i, pkg_path);
            evp_cleanup();
            return false;
        }

        decrypt_aes_ctr(byte_swap(entry.name_offset) / 16, name.data(), byte_swap(entry.name_size));

        auto string_name = std::string(name.begin(), name.end());
        LOG_INFO(string_name);

        if ((byte_swap(entry.type) & 0xFF) == 4 || (byte_swap(entry.type) & 0xFF) == 18) { // Directory
            const auto directory = path / string_name;
            std::error_code error;
            fs::create_directories(directory, error);
            if (error) {
                LOG_ERROR("Cannot create package directory '{}': {}", directory, error.message());
                evp_cleanup();
                return false;
            }
        } else { // File
            const bool is_digs_file = string_name == "sce_sys/package/digs.bin";
            const auto output_name = is_digs_file ? "sce_sys/package/body.bin" : string_name;
            const auto output_path = path / output_name;
            std::error_code error;
            fs::create_directories(output_path.parent_path(), error);
            if (error) {
                LOG_ERROR("Cannot create package directory '{}': {}", output_path.parent_path(), error.message());
                evp_cleanup();
                return false;
            }
            std::ofstream outfile(output_path, std::ios::binary);
            if (!outfile) {
                LOG_ERROR("Cannot create package file '{}'", path / output_name);
                evp_cleanup();
                return false;
            }

            auto offset = byte_swap(entry.data_offset);
            auto data_size = byte_swap(entry.data_size);

            uint8_t counter[0x10];
            ctr_init(counter, pkg_header.pkg_data_iv, offset / 16);
            EVP_DecryptInit_ex(cipher_ctx, cipher_CTR, nullptr, main_key, counter);
            EVP_CIPHER_CTX_set_padding(cipher_ctx, 0);

            if (!seek_pkg_offset(infile, byte_swap(pkg_header.data_offset) + offset)) {
                LOG_ERROR("Cannot seek to package data for '{}'", path / output_name);
                evp_cleanup();
                return false;
            }
            while (data_size != 0) {
                size_t size = data_size < buffer.size() ? data_size : buffer.size();
                if (fread(buffer.data(), 1, size, infile) != size) {
                    LOG_ERROR("Cannot read package data for '{}'", path / output_name);
                    evp_cleanup();
                    return false;
                }

                if (!is_digs_file)
                    EVP_DecryptUpdate(cipher_ctx, buffer.data(), &dec_len, buffer.data(), size);
                else
                    dec_len = static_cast<int>(size);

                outfile.write(reinterpret_cast<char *>(buffer.data()), dec_len);
                if (!outfile) {
                    LOG_ERROR("Cannot write package data for '{}'", path / output_name);
                    evp_cleanup();
                    return false;
                }
                data_size -= size;
            }

            if (!is_digs_file) {
                EVP_DecryptFinal_ex(cipher_ctx, buffer.data(), &dec_len);
                outfile.write(reinterpret_cast<char *>(buffer.data()), dec_len);
            }
            outfile.close();
            if (!outfile) {
                LOG_ERROR("Cannot finish package file '{}'", path / output_name);
                evp_cleanup();
                return false;
            }
        }
        if (progress_callback)
            progress_callback(static_cast<float>(i + 1) / file_count * 99.f);
    }

    if (!write_pkg_metadata(infile, path, pkg_size,
            byte_swap(pkg_header.data_offset), byte_swap(pkg_header.data_size), items_size)) {
        evp_cleanup();
        return false;
    }

    evp_cleanup();

    const auto work_bin = type == PkgType::PKG_TYPE_VITA_PATCH
        ? fs::path{}
        : path / "sce_sys" / "package" / "work.bin";
    if (!create_license(emuenv, license_bytes, license_directory, work_bin))
        return false;

    if (create_appmeta_on_install && (type == PkgType::PKG_TYPE_VITA_APP || type == PkgType::PKG_TYPE_VITA_PATCH)) {
        if (!create_appmeta(emuenv.io, emuenv.vita_fs_path, emuenv.app_info.app_title_id,
                type == PkgType::PKG_TYPE_VITA_PATCH ? AppmetaInstallType::Patch : AppmetaInstallType::Application,
                AppmetaFormat::Protected)) {
            LOG_ERROR("Package extracted, but Appmeta for {} could not be completed; see preceding log messages", emuenv.app_info.app_title_id);
            return false;
        }
    }

    if (progress_callback)
        progress_callback(100);
    return true;
}

std::string find_pkg_zrif(const fs::path &pkg_path, const fs::path &vita_fs_path) {
    FILE *infile = FOPEN(pkg_path.c_str(), "rb");
    if (!infile)
        return {};
    std::unique_ptr<FILE, decltype(&fclose)> infile_guard(infile, &fclose);

    PkgHeader pkg_header{};
    if (fread(&pkg_header, sizeof(PkgHeader), 1, infile) != 1) {
        LOG_ERROR("Cannot read PKG header from '{}'", pkg_path);
        return {};
    }
    uint32_t content_type = 0;
    if (!read_pkg_content_type(infile, pkg_header, content_type)) {
        LOG_ERROR("Cannot read PKG content type from '{}'", pkg_path);
        return {};
    }

    const std::string content_id(pkg_header.content_id);
    if (content_id.size() != 36 || content_id[6] != '-' || content_id[16] != '_' || content_id[19] != '-')
        return {};

    const std::string title_id = content_id.substr(7, 9);
    const auto license_root = vita_fs_path / "ux0" / "license";
    fs::path license_directory;
    switch (content_type) {
    case 0x15:
        license_directory = license_root / "app" / title_id;
        break;
    case 0x16:
        license_directory = license_root / "addcont" / title_id / content_id.substr(20);
        break;
    case 0x1F:
        license_directory = license_root / "theme" / (title_id + "-" + content_id.substr(20));
        break;
    default:
        LOG_ERROR("Unsupported content type {} in PKG '{}'", content_type, pkg_path);
        return {};
    }
    std::error_code error;
    fs::directory_iterator entry(license_directory, error), end;
    if (error == std::errc::no_such_file_or_directory)
        return {};
    if (error) {
        LOG_ERROR("Cannot enumerate PKG license directory '{}': {}", license_directory, error.message());
        return {};
    }
    fs::path license_path;
    while (entry != end) {
        const auto candidate = entry->path();
        const auto status = entry->symlink_status(error);
        if (error) {
            LOG_ERROR("Cannot inspect PKG license file '{}': {}", candidate, error.message());
            return {};
        }
        if (fs::is_regular_file(status) && candidate.extension() == ".rif") {
            license_path = candidate;
            break;
        }
        entry.increment(error);
        if (error) {
            LOG_ERROR("Cannot scan PKG license directory '{}': {}", license_directory, error.message());
            return {};
        }
    }
    if (license_path.empty())
        return {};

    SceNpDrmLicense license{};
    if (!open_license(license_path, license))
        return {};
    const auto license_content_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
    const std::string license_content_id(std::begin(license.content_id), license_content_end);
    const bool license_matches = content_type == 0x15
        ? license_content_id.size() == 36 && license_content_id[6] == '-' && license_content_id[16] == '_'
            && license_content_id[19] == '-' && license_content_id.substr(7, 9) == title_id
        : license_content_id == content_id;
    if (!license_matches) {
        LOG_WARN("License '{}' does not match PKG content ID '{}'", license_path, content_id);
        return {};
    }

    LOG_INFO("Found license file: {}", license_path);
    std::ifstream binfile(license_path, std::ios::in | std::ios::binary | std::ios::ate);
    if (!binfile)
        return {};
    return rif2zrif(binfile);
}

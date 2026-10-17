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
 * @file license.cpp
 * @brief Sony `NpDrm` license and `work.bin` handling
 */

#include <emuenv/state.h>

#include <packages/license.h>
#include <packages/sfo.h>

#include <util/bytes.h>
#include <util/log.h>

#include <zRIF/keyflate.h>

#include <b64/cdecode.h>
#include <b64/cencode.h>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

static constexpr std::array<uint8_t, 16> NPDRM_RIF_NAME_KEY = {
    0x19,
    0xdd,
    0x4f,
    0xb9,
    0x89,
    0x48,
    0x2b,
    0xd4,
    0xcb,
    0x9e,
    0xc9,
    0xc7,
    0x9a,
    0x2e,
    0xfb,
    0xd0,
};

std::optional<std::string> format_rif_file_name(uint64_t account_id, uint64_t kind) {
    std::array<uint8_t, 16> rif_data{};
    for (size_t i = 0; i < sizeof(kind); ++i) {
        rif_data[i] = static_cast<uint8_t>(kind >> (i * 8));
        rif_data[sizeof(kind) + i] = static_cast<uint8_t>(account_id >> (i * 8));
    }

    using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    std::array<uint8_t, 32> encrypted{};
    int written = 0;
    int final_written = 0;
    if (!context
        || EVP_EncryptInit_ex(context.get(), EVP_aes_128_ecb(), nullptr, NPDRM_RIF_NAME_KEY.data(), nullptr) != 1
        || EVP_CIPHER_CTX_set_padding(context.get(), 0) != 1
        || EVP_EncryptUpdate(context.get(), encrypted.data(), &written, rif_data.data(), static_cast<int>(rif_data.size())) != 1
        || EVP_EncryptFinal_ex(context.get(), encrypted.data() + written, &final_written) != 1
        || written + final_written != 16) {
        LOG_ERROR("Failed to format NPDRM RIF filename");
        return std::nullopt;
    }

    constexpr char hex_digits[] = "0123456789abcdef";
    std::string filename;
    filename.reserve(36);
    for (size_t i = 0; i < 16; ++i) {
        const auto byte = encrypted[i];
        filename.push_back(hex_digits[byte >> 4]);
        filename.push_back(hex_digits[byte & 0x0F]);
    }
    filename += ".rif";
    return filename;
}

bool is_no_npdrm_fake_aid(const uint64_t aid) {
    constexpr uint64_t no_npdrm_fake_aid = 0x0123456789ABCDEFULL;
    return aid == no_npdrm_fake_aid;
}

RifFileNameParameters get_rif_file_name_parameters(const SceNpDrmLicense &license) {
    if (is_no_npdrm_fake_aid(license.account_id))
        return { 0, 1 };

    RifFileNameParameters parameters{ license.account_id, 0 };
    const auto license_flags = byte_swap(license.license_flags);
    if (license_flags & 0x400) {
        parameters.account_id = 1;
        parameters.kind = 1;
    } else if ((license_flags & 0xFF) == 13 || !parameters.account_id) {
        parameters.account_id = 0;
        parameters.kind = 1;
    }
    return parameters;
}

bool decode_zrif(const std::string &zRIF, std::array<uint8_t, 512> &license) {
    if (zRIF.empty() || zRIF.size() > 2048)
        return false;

    std::array<char, 2048> buf{};
    base64_decodestate state;
    base64_init_decodestate(&state);
    const int decoded_len = base64_decode_block(zRIF.c_str(), static_cast<int>(zRIF.size()), buf.data(), &state);
    if (decoded_len <= 0)
        return false;

    return inflateKey(reinterpret_cast<const uint8_t *>(buf.data()), decoded_len, license.data(), license.size()) == license.size();
}

bool validate_zrif(const std::string &zRIF) {
    std::array<uint8_t, 512> license{};
    return decode_zrif(zRIF, license);
}

std::string rif2zrif(std::ifstream &binfile) {
    std::array<uint8_t, 512> license{};
    binfile.seekg(0, std::ios::beg);
    if (!binfile.read(reinterpret_cast<char *>(license.data()), license.size()) || binfile.peek() != std::char_traits<char>::eof()) {
        LOG_ERROR("Cannot convert an unreadable or invalid-size RIF license");
        return {};
    }
    std::array<uint8_t, 2048> compressed{};
    const int length = deflateKey(license.data(), license.size(), compressed.data(), compressed.size());
    if (length <= 0 || static_cast<size_t>(length) > compressed.size() - 2) {
        LOG_ERROR("Cannot compress RIF license");
        return {};
    }
    const int padded = (length + 2) / 3 * 3;
    std::vector<char> encoded(static_cast<size_t>(padded) * 2 + 16);
    base64_encodestate state;
    base64_init_encodestate(&state);
    int size = base64_encode_block(reinterpret_cast<const char *>(compressed.data()), padded, encoded.data(), &state);
    size += base64_encode_blockend(encoded.data() + size, &state);
    return std::string(encoded.data(), size);
}

bool open_license(const fs::path &license_path, SceNpDrmLicense &license_buf) {
    memset(&license_buf, 0, sizeof(SceNpDrmLicense));
    std::ifstream license(license_path, std::ios::in | std::ios::binary);
    if (license.is_open()) {
        return static_cast<bool>(license.read(reinterpret_cast<char *>(&license_buf), sizeof(SceNpDrmLicense)));
    }

    return false;
}

static bool is_valid_rif_content_id(const std::string &content_id) {
    return content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-'
        && std::all_of(content_id.begin(), content_id.end(), [](unsigned char c) {
               return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
           });
}

bool copy_license(EmuEnvState &emuenv, const fs::path &license_path, const fs::path &destination_directory) {
    SceNpDrmLicense license_buf;
    if (open_license(license_path, license_buf)) {
        const auto end = std::find(std::begin(license_buf.content_id), std::end(license_buf.content_id), '\0');
        emuenv.license_content_id.assign(std::begin(license_buf.content_id), end);
        if (!is_valid_rif_content_id(emuenv.license_content_id)) {
            LOG_ERROR("License has an invalid content ID: {}", license_path);
            return false;
        }
        emuenv.license_title_id = emuenv.license_content_id.substr(7, 9);
        const auto parameters = get_rif_file_name_parameters(license_buf);
        const auto license_file_name = format_rif_file_name(parameters.account_id, parameters.kind);
        if (!license_file_name) {
            LOG_ERROR("Cannot format the RIF filename for '{}': {}", license_path, emuenv.license_content_id);
            return false;
        }
        const auto license_directory = destination_directory.empty()
            ? emuenv.vita_fs_path / "ux0/license/app" / emuenv.license_title_id
            : destination_directory;
        std::error_code error;
        fs::create_directories(license_directory, error);
        if (error) {
            LOG_ERROR("Cannot create license directory '{}': {}", license_directory, error.message());
            return false;
        }
        const auto license_dst_path = license_directory / *license_file_name;
        std::optional<fs::path> legacy_license_to_remove;
        const auto legacy_directory = emuenv.vita_fs_path / "ux0" / "license" / emuenv.license_title_id;
        if (const auto legacy_license = find_license_for_content_id(legacy_directory, emuenv.license_content_id)) {
            SceNpDrmLicense legacy_buf{};
            std::error_code migration_error;
            if (fs::file_size(*legacy_license, migration_error) == sizeof(SceNpDrmLicense) && !migration_error
                && open_license(*legacy_license, legacy_buf)) {
                auto migrated_path = license_directory / legacy_license->filename();
                bool migrated = false;
                for (uint32_t attempt = 0; attempt < 1000; ++attempt) {
                    if (migrated_path != license_dst_path || std::memcmp(&legacy_buf, &license_buf, sizeof(legacy_buf)) == 0) {
                        std::error_code destination_error;
                        const auto destination_status = fs::symlink_status(migrated_path, destination_error);
                        if (destination_error == std::errc::no_such_file_or_directory || (!destination_error && !fs::exists(destination_status))) {
                            std::error_code copy_error;
                            if (fs::copy_file(*legacy_license, migrated_path, fs::copy_options::none, copy_error)) {
                                SceNpDrmLicense copied_buf{};
                                if (open_license(migrated_path, copied_buf)
                                    && std::memcmp(&copied_buf, &legacy_buf, sizeof(legacy_buf)) == 0) {
                                    migrated = true;
                                    break;
                                }
                                std::error_code remove_error;
                                fs::remove(migrated_path, remove_error);
                                LOG_WARN("Could not verify migrated license '{}'", migrated_path);
                                break;
                            }
                            if (copy_error != std::errc::file_exists) {
                                LOG_WARN("Could not migrate license '{}' to '{}': {}", *legacy_license, migrated_path, copy_error.message());
                                break;
                            }
                        } else if (destination_error) {
                            LOG_WARN("Could not inspect migration destination '{}': {}", migrated_path, destination_error.message());
                            break;
                        } else if (fs::is_regular_file(destination_status)) {
                            SceNpDrmLicense existing_buf{};
                            if (open_license(migrated_path, existing_buf)
                                && std::memcmp(&existing_buf, &legacy_buf, sizeof(legacy_buf)) == 0) {
                                migrated = true;
                                break;
                            }
                        }
                    }

                    if (attempt + 1 == 1000) {
                        LOG_WARN("Could not find a destination for legacy license '{}'", *legacy_license);
                        break;
                    }
                    migrated_path = license_directory / (legacy_license->stem().string() + ".legacy-" + std::to_string(attempt + 1) + legacy_license->extension().string());
                }
                if (migrated)
                    legacy_license_to_remove = *legacy_license;
            } else {
                LOG_WARN("Could not read legacy license '{}' for migration", *legacy_license);
            }
        }

        if (license_path != license_dst_path) {
            error.clear();
            fs::copy_file(license_path, license_dst_path, fs::copy_options::overwrite_existing, error);
            if (error) {
                LOG_ERROR("Fail copy license file to '{}': {}", license_dst_path, error.message());
                return false;
            }
            LOG_INFO("Success copy license file to: {}", license_dst_path);
        }
        if (legacy_license_to_remove) {
            if (!fs::remove(*legacy_license_to_remove, error))
                LOG_WARN("Migrated license remains at '{}': {}", *legacy_license_to_remove,
                    error ? error.message() : "source file was not removed");
            error.clear();
            fs::remove(legacy_directory, error);
            if (error && error != std::errc::directory_not_empty)
                LOG_WARN("Could not remove empty legacy license directory '{}': {}", legacy_directory, error.message());
        }
        return true;
    } else
        LOG_ERROR("License file is corrupted at: {}", license_path);

    return false;
}

std::optional<fs::path> find_license_for_content_id(const fs::path &directory, const std::string &content_id) {
    std::error_code error;
    fs::directory_iterator entry(directory, error), end;
    if (error == std::errc::no_such_file_or_directory)
        return std::nullopt;
    if (error) {
        LOG_ERROR("Cannot enumerate license directory '{}': {}", directory, error.message());
        return std::nullopt;
    }

    while (entry != end) {
        const auto candidate = entry->path();
        std::error_code status_error;
        const auto status = entry->symlink_status(status_error);
        if (status_error) {
            LOG_ERROR("Cannot inspect license file '{}': {}", candidate, status_error.message());
            return std::nullopt;
        }
        if (fs::is_regular_file(status) && candidate.extension() == ".rif") {
            SceNpDrmLicense license{};
            if (open_license(candidate, license)) {
                const auto content_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
                if (std::string(std::begin(license.content_id), content_end) == content_id)
                    return candidate;
            }
        }
        entry.increment(error);
        if (error) {
            LOG_ERROR("Cannot scan license directory '{}': {}", directory, error.message());
            return std::nullopt;
        }
    }
    return std::nullopt;
}

static std::string get_license_content_id(const SceNpDrmLicense &license) {
    const auto content_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
    return std::string(std::begin(license.content_id), content_end);
}

static bool is_app_license_for_title(const std::string &content_id, const std::string &title_id) {
    return content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-'
        && content_id.substr(7, 9) == title_id;
}

namespace {

enum class LegacyContentLocation {
    App,
    Addcont,
    Theme
};

struct LegacyContent {
    std::string content_id;
    std::string title_id;
    std::string category;
    fs::path license_directory;
    fs::path work_bin;
};

struct LegacyRif {
    fs::path path;
    std::string content_id;
    SceNpDrmLicense license{};
    bool valid = false;
};

struct LegacyContentDestination {
    fs::path license_directory;
    fs::path work_bin;
};

template <typename Callback>
bool for_each_entry(const fs::path &directory, Callback callback) {
    std::error_code error;
    fs::directory_iterator entry(directory, error), end;
    if (error == std::errc::no_such_file_or_directory)
        return true;
    if (error) {
        LOG_ERROR("Cannot enumerate directory '{}': {}", directory, error.message());
        return false;
    }

    while (entry != end) {
        const auto path = entry->path();
        const auto status = entry->symlink_status(error);
        if (error) {
            LOG_ERROR("Cannot inspect directory entry '{}': {}", path, error.message());
            return false;
        }
        if (!callback(path, status))
            return false;
        entry.increment(error);
        if (error) {
            LOG_ERROR("Cannot continue enumerating directory '{}': {}", directory, error.message());
            return false;
        }
    }
    return true;
}

bool is_valid_legacy_content_id(const std::string &content_id) {
    return content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-'
        && std::all_of(content_id.begin(), content_id.end(), [](unsigned char c) {
               return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
           });
}

bool scan_legacy_content(const fs::path &directory, LegacyContentLocation location, const fs::path &license_root,
    std::unordered_map<std::string, std::vector<LegacyContentDestination>> &content_destinations,
    std::vector<std::pair<fs::path, fs::path>> &theme_renames, bool &has_unresolved_content) {
    const auto param_path = directory / "sce_sys" / "param.sfo";
    std::error_code error;
    const auto status = fs::symlink_status(param_path, error);
    if (error == std::errc::no_such_file_or_directory)
        return true;
    if (error) {
        LOG_ERROR("Cannot inspect content SFO '{}': {}", param_path, error.message());
        return false;
    }
    if (!fs::is_regular_file(status)) {
        LOG_WARN("Ignoring content without a regular param.sfo: {}", param_path);
        return true;
    }

    const auto size = fs::file_size(param_path, error);
    if (error || size > 1024 * 1024) {
        LOG_ERROR("Cannot read content SFO '{}': {}", param_path, error ? error.message() : "file is too large");
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    std::ifstream input(param_path, std::ios::binary);
    if (!input || (!bytes.empty() && !input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))) {
        LOG_ERROR("Cannot read content SFO '{}'", param_path);
        return false;
    }

    SfoFile sfo_file;
    if (!sfo::load(sfo_file, bytes)) {
        LOG_ERROR("Invalid content SFO '{}'", param_path);
        return false;
    }

    LegacyContent content;
    if (!sfo::get_data_by_key(content.category, sfo_file, "CATEGORY"))
        return true;

    switch (location) {
    case LegacyContentLocation::App:
        if (content.category != "gd" && content.category != "gda" && !content.category.starts_with("gp"))
            return true;
        break;
    case LegacyContentLocation::Addcont:
        if (content.category != "ac")
            return true;
        break;
    case LegacyContentLocation::Theme:
        if (content.category != "ac" && content.category != "theme")
            return true;
        break;
    }

    const bool has_content_id = sfo::get_data_by_key(content.content_id, sfo_file, "CONTENT_ID");
    const bool has_title_id = sfo::get_data_by_key(content.title_id, sfo_file, "TITLE_ID");
    const bool valid_content_id = has_content_id && is_valid_legacy_content_id(content.content_id);
    const auto content_title_id = valid_content_id ? content.content_id.substr(7, 9) : std::string{};
    if (!valid_content_id || !has_title_id || (location == LegacyContentLocation::App && content.title_id != content_title_id)) {
        if (location == LegacyContentLocation::App) {
            LOG_INFO("Ignoring non-official app in '{}': CATEGORY='{}', CONTENT_ID='{}', TITLE_ID='{}' (fields present: CONTENT_ID={}, TITLE_ID={})",
                param_path, content.category, content.content_id, content.title_id, has_content_id, has_title_id);
        } else {
            LOG_WARN("Skipping content in '{}': CATEGORY='{}', CONTENT_ID='{}', TITLE_ID='{}' (fields present: CONTENT_ID={}, TITLE_ID={})",
                param_path, content.category, content.content_id, content.title_id, has_content_id, has_title_id);
            has_unresolved_content = true;
        }
        return true;
    }

    if (location != LegacyContentLocation::App && content.title_id != content_title_id)
        LOG_INFO("Using CONTENT_ID title ID '{}' instead of SFO TITLE_ID '{}' for content '{}'", content_title_id, content.title_id, content.content_id);
    content.title_id = content_title_id;

    const auto suffix = content.content_id.substr(20);
    if (location == LegacyContentLocation::App) {
        content.license_directory = license_root / "app" / content.title_id;
        content.work_bin = directory / "sce_sys" / "package" / "work.bin";
    } else if (location == LegacyContentLocation::Theme) {
        const auto destination = directory.parent_path() / (content.title_id + "-" + suffix);
        if (destination != directory)
            theme_renames.emplace_back(directory, destination);
        content.license_directory = license_root / "theme" / (content.title_id + "-" + suffix);
        content.work_bin = destination / "sce_sys" / "package" / "work.bin";
    } else {
        content.license_directory = license_root / "addcont" / content.title_id / suffix;
        content.work_bin = directory / "sce_sys" / "package" / "work.bin";
    }

    auto &destinations = content_destinations[content.content_id];
    const auto existing = std::find_if(destinations.begin(), destinations.end(), [&](const LegacyContentDestination &destination) {
        return destination.license_directory == content.license_directory && destination.work_bin == content.work_bin;
    });
    if (existing == destinations.end()) {
        if (!destinations.empty())
            LOG_INFO("Content ID '{}' is installed in multiple locations; migrating its license to each", content.content_id);
        destinations.push_back({ content.license_directory, content.work_bin });
    }
    return true;
}

bool scan_legacy_themes(const fs::path &ux0, const fs::path &license_root,
    std::unordered_map<std::string, std::vector<LegacyContentDestination>> &content_destinations,
    std::vector<std::pair<fs::path, fs::path>> &theme_renames, bool &has_unresolved_content) {
    const auto theme_root = ux0 / "theme";
    return for_each_entry(theme_root, [&](const fs::path &path, const fs::file_status &status) {
        return !fs::is_directory(status)
            || scan_legacy_content(path, LegacyContentLocation::Theme, license_root, content_destinations, theme_renames, has_unresolved_content);
    });
}

bool scan_legacy_contents(const fs::path &ux0, const fs::path &license_root,
    std::unordered_map<std::string, std::vector<LegacyContentDestination>> &content_destinations,
    std::vector<std::pair<fs::path, fs::path>> &theme_renames, bool &has_unresolved_content) {
    const auto app_root = ux0 / "app";
    if (!for_each_entry(app_root, [&](const fs::path &path, const fs::file_status &status) {
            return !fs::is_directory(status)
                || scan_legacy_content(path, LegacyContentLocation::App, license_root, content_destinations, theme_renames, has_unresolved_content);
        }))
        return false;

    const auto addcont_root = ux0 / "addcont";
    if (!for_each_entry(addcont_root, [&](const fs::path &title_path, const fs::file_status &title_status) {
            if (!fs::is_directory(title_status))
                return true;
            return for_each_entry(title_path, [&](const fs::path &content_path, const fs::file_status &content_status) {
                return !fs::is_directory(content_status)
                    || scan_legacy_content(content_path, LegacyContentLocation::Addcont, license_root, content_destinations, theme_renames, has_unresolved_content);
            });
        }))
        return false;

    return scan_legacy_themes(ux0, license_root, content_destinations, theme_renames, has_unresolved_content);
}

bool copy_legacy_rif_to_work_bin(const LegacyRif &legacy_rif, const fs::path &work_bin) {
    std::error_code error;
    fs::create_directories(work_bin.parent_path(), error);
    if (error) {
        LOG_ERROR("Cannot create work.bin directory '{}': {}", work_bin.parent_path(), error.message());
        return false;
    }

    const auto status = fs::symlink_status(work_bin, error);
    if (error != std::errc::no_such_file_or_directory && error) {
        LOG_ERROR("Cannot inspect work.bin '{}': {}", work_bin, error.message());
        return false;
    }
    if (!error && fs::exists(status) && !fs::is_regular_file(status)) {
        LOG_ERROR("Cannot copy license to non-regular work.bin '{}'", work_bin);
        return false;
    }

    error.clear();
    if (!fs::copy_file(legacy_rif.path, work_bin, fs::copy_options::overwrite_existing, error)) {
        LOG_ERROR("Cannot copy legacy license '{}' to work.bin '{}': {}", legacy_rif.path, work_bin, error.message());
        return false;
    }
    SceNpDrmLicense copied{};
    if (fs::file_size(work_bin, error) != sizeof(copied) || error
        || !open_license(work_bin, copied)
        || std::memcmp(&copied, &legacy_rif.license, sizeof(copied)) != 0) {
        LOG_ERROR("Could not verify work.bin '{}' copied from '{}'", work_bin, legacy_rif.path);
        return false;
    }
    return true;
}

bool copy_legacy_rif_to_destination(const LegacyRif &legacy_rif, const LegacyContentDestination &content_destination) {
    const auto parameters = get_rif_file_name_parameters(legacy_rif.license);
    const auto filename = format_rif_file_name(parameters.account_id, parameters.kind);
    if (!filename) {
        LOG_ERROR("Cannot format canonical filename for legacy license '{}'", legacy_rif.path);
        return false;
    }
    const auto destination = content_destination.license_directory / *filename;
    std::error_code error;
    fs::create_directories(content_destination.license_directory, error);
    if (error) {
        LOG_ERROR("Cannot create license directory '{}': {}", content_destination.license_directory, error.message());
        return false;
    }

    const auto destination_status = fs::symlink_status(destination, error);
    if (error != std::errc::no_such_file_or_directory && error) {
        LOG_ERROR("Cannot inspect license destination '{}': {}", destination, error.message());
        return false;
    }
    if (!error && fs::exists(destination_status)) {
        SceNpDrmLicense existing{};
        if (!fs::is_regular_file(destination_status)
            || fs::file_size(destination, error) != sizeof(existing) || error
            || !open_license(destination, existing)
            || std::memcmp(&existing, &legacy_rif.license, sizeof(existing)) != 0) {
            LOG_ERROR("Cannot migrate legacy license '{}' because '{}' already contains different data", legacy_rif.path, destination);
            return false;
        }
    } else {
        error.clear();
        if (!fs::copy_file(legacy_rif.path, destination, fs::copy_options::none, error)) {
            LOG_ERROR("Cannot copy legacy license '{}' to '{}': {}", legacy_rif.path, destination, error.message());
            return false;
        }
        SceNpDrmLicense copied{};
        if (!open_license(destination, copied) || std::memcmp(&copied, &legacy_rif.license, sizeof(copied)) != 0) {
            std::error_code remove_error;
            fs::remove(destination, remove_error);
            LOG_ERROR("Could not verify migrated license '{}'", destination);
            return false;
        }
    }

    if (!copy_legacy_rif_to_work_bin(legacy_rif, content_destination.work_bin))
        return false;
    return true;
}

bool migrate_legacy_rif(const LegacyRif &legacy_rif, const std::vector<LegacyContentDestination> &content_destinations) {
    for (const auto &content_destination : content_destinations) {
        if (!copy_legacy_rif_to_destination(legacy_rif, content_destination))
            return false;
    }

    std::error_code error;
    error.clear();
    if (!fs::remove(legacy_rif.path, error) || error) {
        LOG_ERROR("Could not remove migrated legacy license '{}': {}", legacy_rif.path,
            error ? error.message() : "source file was not removed");
        return false;
    }
    LOG_INFO("Migrated legacy license '{}' to {} installed location(s)", legacy_rif.path, content_destinations.size());
    return true;
}

} // namespace

bool migrate_legacy_licenses(const fs::path &vita_fs_path) {
    const auto ux0 = vita_fs_path / "ux0";
    const auto license_root = ux0 / "license";
    std::vector<fs::path> legacy_directories;
    if (!for_each_entry(license_root, [&](const fs::path &path, const fs::file_status &status) {
            if (fs::is_directory(status) && path.filename() != "app" && path.filename() != "addcont" && path.filename() != "theme")
                legacy_directories.push_back(path);
            return true;
        }))
        return false;
    if (legacy_directories.empty())
        return true;

    LOG_INFO("Starting legacy license migration from '{}'", license_root);
    std::unordered_map<std::string, std::vector<LegacyContentDestination>> content_destinations;
    std::vector<std::pair<fs::path, fs::path>> theme_renames;
    bool has_unresolved_content = false;
    if (!scan_legacy_contents(ux0, license_root, content_destinations, theme_renames, has_unresolved_content))
        return false;

    std::vector<LegacyRif> legacy_rifs;
    const auto collect_legacy_rif = [&](const fs::path &path, const fs::file_status &status) {
        if (!fs::is_regular_file(status) || path.extension() != ".rif")
            return true;
        LegacyRif legacy_rif;
        legacy_rif.path = path;
        std::error_code error;
        const auto size = fs::file_size(path, error);
        if (error) {
            LOG_ERROR("Cannot inspect legacy license '{}': {}", path, error.message());
            return false;
        }
        if (size == sizeof(legacy_rif.license) && open_license(path, legacy_rif.license)) {
            legacy_rif.content_id = get_license_content_id(legacy_rif.license);
            legacy_rif.valid = true;
        } else {
            LOG_WARN("Legacy RIF '{}' is invalid and will be removed as an orphan", path);
        }
        legacy_rifs.push_back(std::move(legacy_rif));
        return true;
    };
    const auto collect_legacy_rifs_in_directory = [&](const fs::path &directory) {
        return for_each_entry(directory, [&](const fs::path &path, const fs::file_status &status) {
            return collect_legacy_rif(path, status);
        });
    };
    for (const auto &directory : legacy_directories) {
        if (!collect_legacy_rifs_in_directory(directory))
            return false;
    }

    for (const auto &[source, destination] : theme_renames) {
        std::error_code error;
        const auto destination_status = fs::symlink_status(destination, error);
        if (error != std::errc::no_such_file_or_directory && error) {
            LOG_ERROR("Cannot inspect theme destination '{}': {}", destination, error.message());
            return false;
        }
        if (!error && fs::exists(destination_status)) {
            if (!fs::is_directory(destination_status)) {
                LOG_ERROR("Cannot replace legacy theme '{}' because destination '{}' is not a directory", source, destination);
                return false;
            }
            error.clear();
            fs::remove_all(source, error);
            if (error) {
                LOG_ERROR("Cannot remove legacy theme '{}' because destination '{}' already exists: {}", source, destination, error.message());
                return false;
            }
            LOG_INFO("Removed legacy theme directory '{}' because canonical theme '{}' already exists", source, destination);
            continue;
        }
        error.clear();
        fs::rename(source, destination, error);
        if (error) {
            LOG_ERROR("Cannot rename theme '{}' to '{}': {}", source, destination, error.message());
            return false;
        }
        LOG_INFO("Renamed theme directory '{}' to '{}'", source, destination);
    }

    std::vector<fs::path> orphaned_licenses;
    for (const auto &legacy_rif : legacy_rifs) {
        const auto destination = legacy_rif.valid ? content_destinations.find(legacy_rif.content_id) : content_destinations.end();
        if (destination == content_destinations.end()) {
            if (has_unresolved_content)
                LOG_WARN("Retaining legacy license '{}' because some installed content could not be matched", legacy_rif.path);
            else
                orphaned_licenses.push_back(legacy_rif.path);
            continue;
        }
        if (!migrate_legacy_rif(legacy_rif, destination->second))
            return false;
    }

    for (const auto &orphan : orphaned_licenses) {
        std::error_code error;
        if (!fs::remove(orphan, error) || error) {
            LOG_ERROR("Cannot remove orphaned legacy license '{}': {}", orphan,
                error ? error.message() : "source file was not removed");
            return false;
        }
        LOG_INFO("Removed orphaned legacy license '{}'", orphan);
    }

    bool complete = true;
    for (const auto &directory : legacy_directories) {
        std::error_code error;
        if (!fs::remove(directory, error)) {
            if (error) {
                LOG_WARN("Could not remove legacy license directory '{}': {}", directory, error.message());
                complete = false;
            } else {
                LOG_WARN("Legacy license directory '{}' is not empty; migration will be retried", directory);
                complete = false;
            }
        }
    }
    if (!complete)
        return false;

    LOG_INFO("Legacy license migration completed");
    return true;
}

static bool restore_app_license_from_work_bin(EmuEnvState &emuenv, const std::string &title_id, const std::string &content_id,
    const fs::path &license_directory) {
    const auto work_bin = emuenv.vita_fs_path / "ux0" / "app" / title_id / "sce_sys" / "package" / "work.bin";
    std::error_code error;
    const auto status = fs::symlink_status(work_bin, error);
    if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status)))
        return false;
    if (error || !fs::is_regular_file(status)) {
        LOG_ERROR("Cannot inspect app work.bin '{}': {}", work_bin, error ? error.message() : "not a regular file");
        return false;
    }

    if (fs::file_size(work_bin, error) != sizeof(SceNpDrmLicense) || error) {
        LOG_ERROR("Cannot restore app license from invalid work.bin '{}': {}", work_bin,
            error ? error.message() : "invalid file size");
        return false;
    }
    SceNpDrmLicense source_license{};
    if (!open_license(work_bin, source_license) || get_license_content_id(source_license) != content_id
        || !is_app_license_for_title(content_id, title_id)) {
        LOG_WARN("App work.bin does not contain the requested license for '{}'", content_id);
        return false;
    }

    const auto parameters = get_rif_file_name_parameters(source_license);
    const auto filename = format_rif_file_name(parameters.account_id, parameters.kind);
    if (!filename) {
        LOG_ERROR("Cannot format restored app RIF filename for '{}': {}", work_bin, content_id);
        return false;
    }
    const auto destination = license_directory / *filename;
    const auto destination_status = fs::symlink_status(destination, error);
    if (error != std::errc::no_such_file_or_directory && (error || fs::exists(destination_status))) {
        SceNpDrmLicense existing_license{};
        if (!error && fs::is_regular_file(destination_status) && open_license(destination, existing_license)
            && get_license_content_id(existing_license) == content_id)
            return true;
        LOG_ERROR("Cannot restore app license without replacing existing file '{}': {}", destination,
            error ? error.message() : "destination contains a different or invalid license");
        return false;
    }

    return copy_license(emuenv, work_bin, license_directory);
}

void get_license(EmuEnvState &emuenv, const std::string &title_id, const std::string &content_id) {
    const auto cached_license = emuenv.license.rif.find(title_id);
    const bool has_cached_key = cached_license != emuenv.license.rif.end()
        && std::any_of(std::begin(cached_license->second.key1), std::end(cached_license->second.key1), [](uint8_t byte) {
               return byte != 0;
           });
    if (!title_id.starts_with("PCS") || has_cached_key)
        return;

    // Get license buffer corresponding to the title id
    auto &license_buf = emuenv.license.rif[title_id];
    license_buf = {};

    // Open license file
    const auto license_directory = emuenv.vita_fs_path / "ux0/license/app" / title_id;
    auto license_path = find_license_for_content_id(license_directory, content_id);
    if (!license_path) {
        const auto legacy_directory = emuenv.vita_fs_path / "ux0/license" / title_id;
        if (const auto legacy_license = find_license_for_content_id(legacy_directory, content_id);
            legacy_license && copy_license(emuenv, *legacy_license, license_directory))
            license_path = find_license_for_content_id(license_directory, content_id);
    }
    if (!license_path && restore_app_license_from_work_bin(emuenv, title_id, content_id, license_directory))
        license_path = find_license_for_content_id(license_directory, content_id);
    if (!license_path || !open_license(*license_path, license_buf)) {
        LOG_WARN("Matching app license is missing for '{}', using default value.", content_id);
        const auto RETAIL_APP_PATH{ emuenv.vita_fs_path / "ux0/app" / title_id / "sce_sys/retail/livearea" };
        if (fs::exists(RETAIL_APP_PATH))
            license_buf.sku_flag = 1;
        else
            license_buf.sku_flag = 0;
    } else
        license_buf.sku_flag = byte_swap(license_buf.sku_flag); // Convert to little endian
}

static bool write_license_file(const fs::path &path, const std::array<uint8_t, 512> &license) {
    std::error_code error;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), error);
    if (error) {
        LOG_ERROR("Cannot create license file directory '{}': {}", path.parent_path(), error.message());
        return false;
    }

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        LOG_ERROR("Cannot open license file '{}' for writing", path);
        return false;
    }
    output.write(reinterpret_cast<const char *>(license.data()), static_cast<std::streamsize>(license.size()));
    if (!output) {
        LOG_ERROR("Cannot write license file '{}'", path);
        return false;
    }
    output.close();
    if (!output) {
        LOG_ERROR("Cannot finish license file '{}'", path);
        return false;
    }
    return true;
}

bool create_license(EmuEnvState &emuenv, const std::array<uint8_t, 512> &license, const fs::path &destination_directory,
    const fs::path &work_bin_path) {
    std::error_code error;
    fs::create_directories(emuenv.cache_path, error);
    if (error) {
        LOG_ERROR("Cannot create license cache directory '{}': {}", emuenv.cache_path, error.message());
        return false;
    }

    const auto temp_license_path = emuenv.cache_path / "temp_licence.rif";
    const auto remove_temp_license = [&]() {
        error.clear();
        if (!fs::remove(temp_license_path, error) && error)
            LOG_WARN("Could not remove temporary license file '{}': {}", temp_license_path, error.message());
    };
    if (!write_license_file(temp_license_path, license)) {
        remove_temp_license();
        return false;
    }
    if (!work_bin_path.empty() && !write_license_file(work_bin_path, license)) {
        remove_temp_license();
        return false;
    }
    if (!work_bin_path.empty())
        LOG_INFO("Created package work.bin '{}'", work_bin_path);

    const bool copied = copy_license(emuenv, temp_license_path, destination_directory);
    remove_temp_license();
    return copied;
}

bool create_license(EmuEnvState &emuenv, const std::string &zRIF, const fs::path &destination_directory) {
    std::array<uint8_t, 512> license{};
    if (!decode_zrif(zRIF, license)) {
        LOG_ERROR("Invalid zRIF key provided");
        return false;
    }
    return create_license(emuenv, license, destination_directory);
}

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
 * @file pup.cpp
 * @brief PlayStation Update Package (`.pup`) handling
 *
 * On the PlayStation Vita and just like any other PlayStation console, PUP packages
 * contain firmware updates
 */

#include <openssl/evp.h>
#include <packages/exfat.h>
#include <packages/sce_types.h>
#include <util/fs.h>
#include <util/syscon_nvs.h>

#include <algorithm>
#include <array>
#include <climits>
#include <fstream>
#include <map>
#include <optional>

// Credits to TeamMolecule for their original work on this https://github.com/TeamMolecule/sceutils

static const std::map<int, std::string> PUP_TYPES = {
    { 0x100, "version.txt" },
    { 0x101, "license.xml" },
    { 0x200, "psp2swu.self" },
    { 0x204, "cui_setupper.self" },
    { 0x400, "package_scewm.wm" },
    { 0x401, "package_sceas.as" },
    { 0x2005, "UpdaterES1.CpUp" },
    { 0x2006, "UpdaterES2.CpUp" },
};

struct Sa0Chunk {
    fs::path name;
    uint64_t size;
};

struct Sa0Package {
    uint32_t version;
    std::vector<Sa0Chunk> chunks;
};

static std::optional<Sa0Package> inspect_sa0_package(const fs::path &directory) {
    std::vector<fs::path> paths;
    for (const auto &entry : fs::directory_iterator(directory)) {
        if (entry.path().filename().string().starts_with("sa0-"))
            paths.push_back(entry.path());
    }
    std::ranges::sort(paths);
    if (paths.empty() || paths.size() > 64) {
        LOG_ERROR("Invalid number of sa0 package chunks: {}", paths.size());
        return std::nullopt;
    }
    Sa0Package result{};
    uint64_t next_offset = 0;
    for (size_t i = 0; i < paths.size(); ++i) {
        std::array<char, HEADER_LENGTH> header{};
        std::ifstream input(paths[i], std::ios::binary);
        if (!input.read(header.data(), header.size())) {
            LOG_ERROR("Cannot read sa0 package header: {}", fs_utils::path_to_utf8(paths[i]));
            return std::nullopt;
        }
        uint64_t meta = 0;
        memcpy(&meta, header.data() + 16, sizeof(meta));
        if (meta > header.size() - SpkgHeader::Size) {
            LOG_ERROR("Invalid sa0 package metadata offset");
            return std::nullopt;
        }
        const char *info = header.data() + meta;
        uint32_t type = 0;
        uint64_t version = 0, offset = 0, size = 0, index = 0, count = 0;
        memcpy(&type, info + 4, sizeof(type));
        memcpy(&version, info + 16, sizeof(version));
        memcpy(&offset, info + 80, sizeof(offset));
        memcpy(&size, info + 88, sizeof(size));
        memcpy(&index, info + 96, sizeof(index));
        memcpy(&count, info + 104, sizeof(count));
        if (type != static_cast<uint32_t>(SpkgType::SA0) || version > UINT32_MAX || version == syscon_nvs::UNPROGRAMMED
            || count != paths.size() || index != i + 1 || offset != next_offset || size == 0 || size > UINT64_MAX - next_offset
            || (i != 0 && version != result.version)) {
            LOG_ERROR("Inconsistent sa0 package chunk: {}", fs_utils::path_to_utf8(paths[i]));
            return std::nullopt;
        }
        result.version = static_cast<uint32_t>(version);
        result.chunks.push_back({ paths[i].filename(), size });
        next_offset += size;
    }
    return result;
}

static constexpr std::array SPKG_NAMES = {
    "unknown0",
    "os0",
    "unknown2",
    "unknown3",
    "vs0_chmod",
    "unknown5",
    "unknown6",
    "unknown7",
    "syscon_firmware",
    "boot_slb2",
    "vs0",
    "cp_firmware",
    "motion_firmware",
    "bbmc_firmware",
    "unknownE",
    "motion_magnetometer",
    "touch10",
    "touch11",
    "bic_firmware",
    "bic_data_flash",
    "syscon_config",
    "os0_bank_switch",
    "vs0_tarpatch",
    "sa0",
    "pd0",
    "syscon_downloader",
    "unknown1A",
    "psp_emulist",
    "preinstall_data_patch",
};

static std::string make_filename(const unsigned char *hdr, int64_t filetype, int &typecount) {
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t flags = 0;
    uint32_t moffs = 0;
    uint64_t metaoffs = 0;
    memcpy(&magic, &hdr[0], 4);
    memcpy(&version, &hdr[4], 4);
    memcpy(&flags, &hdr[8], 4);
    memcpy(&moffs, &hdr[12], 4);
    memcpy(&metaoffs, &hdr[16], 8);

    if (magic == SCE_MAGIC && version == 3 && flags == 0x30040 && metaoffs <= HEADER_LENGTH - 8) {
        uint32_t type = 0;
        memcpy(&type, hdr + metaoffs + 4, sizeof(type));

        if (type < SPKG_NAMES.size()) {
            std::string name = fmt::format("{}-{:0>2}.pkg", SPKG_NAMES[type], typecount);
            typecount++;
            return name;
        }
    }
    return fmt::format("unknown-0x{:X}.pkg", filetype);
}

static bool extract_pup_files(const fs::path &pup, const fs::path &output) {
    constexpr int SCEUF_HEADER_SIZE = 0x80;
    constexpr int SCEUF_FILEREC_SIZE = 0x20;
    FILE *infile = FOPEN(pup.c_str(), "rb");
    if (!infile) {
        LOG_CRITICAL("Failed to load pup file in path: {}", fs_utils::path_to_utf8(pup));
        return false;
    }

    char header[SCEUF_HEADER_SIZE]{};
    if (fread(header, SCEUF_HEADER_SIZE, 1, infile) != 1) {
        LOG_ERROR("Failed to read PUP header: {}", fs_utils::path_to_utf8(pup));
        fclose(infile);
        return false;
    }

    if (strncmp(header, "SCEUF", 5) != 0) {
        LOG_ERROR("Invalid PUP");
        fclose(infile);
        return false;
    }

    uint32_t cnt = 0;
    uint32_t pup_version = 0;
    uint32_t firmware_version = 0;
    uint32_t build_number = 0;
    memcpy(&cnt, &header[0x18], 4);
    memcpy(&pup_version, &header[8], 4);
    memcpy(&firmware_version, &header[0x10], 4);
    memcpy(&build_number, &header[0x14], 4);

    LOG_INFO("PUP Version: 0x{:0}", pup_version);
    LOG_INFO("Firmware Version: 0x{:X}", firmware_version);
    LOG_INFO("Build Number: {:0}", build_number);
    LOG_INFO("Number Of Files: {}", cnt);

    std::error_code file_error;
    const uintmax_t pup_size = fs::file_size(pup, file_error);
    if (file_error || cnt > (pup_size - SCEUF_HEADER_SIZE) / SCEUF_FILEREC_SIZE) {
        LOG_ERROR("Invalid PUP file table: {}", fs_utils::path_to_utf8(pup));
        fclose(infile);
        return false;
    }
    int typecount = 0;
    for (uint32_t x = 0; x < cnt; x++) {
        if (fseek(infile, SCEUF_HEADER_SIZE + x * SCEUF_FILEREC_SIZE, SEEK_SET) != 0) {
            LOG_ERROR("Failed to seek in PUP file table");
            fclose(infile);
            return false;
        }
        char rec[SCEUF_FILEREC_SIZE]{};
        if (fread(rec, SCEUF_FILEREC_SIZE, 1, infile) != 1) {
            LOG_ERROR("Failed to read PUP file table");
            fclose(infile);
            return false;
        }

        uint64_t filetype = 0;
        uint64_t offset = 0;
        uint64_t length = 0;
        uint64_t flags = 0;

        memcpy(&filetype, &rec[0], 8);
        memcpy(&offset, &rec[8], 8);
        memcpy(&length, &rec[16], 8);
        memcpy(&flags, &rec[24], 8);
        if (offset > pup_size || length > pup_size - offset || offset > LONG_MAX || length > SIZE_MAX) {
            LOG_ERROR("Invalid PUP entry range for type 0x{:X}", filetype);
            fclose(infile);
            return false;
        }

        std::string filename = "";
        if (PUP_TYPES.contains(filetype)) {
            filename = PUP_TYPES.at(filetype);
        } else {
            unsigned char hdr[HEADER_LENGTH]{};
            const size_t header_size = static_cast<size_t>(std::min<uint64_t>(length, sizeof(hdr)));
            if (fseek(infile, static_cast<long>(offset), SEEK_SET) != 0 || fread(hdr, 1, header_size, infile) != header_size) {
                LOG_ERROR("Invalid PUP package header for type 0x{:X}", filetype);
                fclose(infile);
                return false;
            }
            filename = header_size == sizeof(hdr) ? make_filename(hdr, filetype, typecount) : fmt::format("unknown-0x{:X}.pkg", filetype);
        }

        std::ofstream outfile(output / filename, std::ios::binary);
        if (!outfile || fseek(infile, static_cast<long>(offset), SEEK_SET) != 0) {
            LOG_ERROR("Failed to extract PUP entry {}", filename);
            fclose(infile);
            return false;
        }
        std::vector<char> buffer(length);
        if (length && fread(buffer.data(), 1, static_cast<size_t>(length), infile) != length) {
            LOG_ERROR("Failed to read PUP entry {}", filename);
            fclose(infile);
            return false;
        }
        outfile.write(buffer.data(), static_cast<std::streamsize>(length));

        outfile.close();
        if (!outfile) {
            LOG_ERROR("Failed to write PUP entry {}", filename);
            fclose(infile);
            return false;
        }
    }
    fclose(infile);
    return true;
}

static bool decrypt_segments(std::ifstream &infile, const fs::path &outdir, const fs::path &filename, KeyStore &SCE_KEYS) {
    char sceheaderbuffer[SceHeader::Size]{};
    if (!infile.read(sceheaderbuffer, SceHeader::Size)) {
        LOG_ERROR("Failed to read firmware package header: {}", fs_utils::path_to_utf8(filename));
        return false;
    }
    const SceHeader sce_hdr = SceHeader(sceheaderbuffer);
    infile.seekg(0, std::ios::end);
    const auto file_size = infile.tellg();
    if (file_size < 0 || sce_hdr.sce_type != SceType::SPKG || sce_hdr.header_length > static_cast<uint64_t>(file_size)
        || static_cast<uint64_t>(file_size) - sce_hdr.header_length < SpkgHeader::Size) {
        LOG_ERROR("Invalid firmware package: {}", fs_utils::path_to_utf8(filename));
        return false;
    }

    const auto sysver = std::get<0>(get_key_type(infile, sce_hdr));
    const SelfType selftype = std::get<1>(get_key_type(infile, sce_hdr));

    // Reset the offset to the beginning of the file
    infile.seekg(0, std::ios::beg);

    // Read the entire file into a buffer and get the segments
    const auto input = std::vector<uint8_t>(std::istreambuf_iterator<char>(infile), std::istreambuf_iterator<char>());
    const auto scesegs = get_segments(input.data(), sce_hdr, SCE_KEYS, sysver, selftype);
    if (scesegs.size() != 1) {
        LOG_ERROR("Expected one segment in firmware package: {}", fs_utils::path_to_utf8(filename));
        return false;
    }
    EVP_CIPHER_CTX *cipher_ctx = EVP_CIPHER_CTX_new();
    EVP_CIPHER *cipher = EVP_CIPHER_fetch(nullptr, "AES-128-CTR", nullptr);
    if (!cipher_ctx || !cipher) {
        LOG_ERROR("Failed to initialize firmware package cipher");
        EVP_CIPHER_CTX_free(cipher_ctx);
        EVP_CIPHER_free(cipher);
        return false;
    }
    bool success = true;
    for (const auto &sceseg : scesegs) {
        if (sceseg.offset > input.size() || sceseg.size > input.size() - sceseg.offset || sceseg.size > INT_MAX
            || sceseg.key.size() != 16 || sceseg.iv.size() != 16) {
            LOG_ERROR("Invalid firmware package segment: {}", fs_utils::path_to_utf8(filename));
            success = false;
            break;
        }
        std::ofstream outfile(outdir / fs_utils::path_concat(filename, ".seg02"), std::ios::binary);
        infile.clear();
        infile.seekg(sceseg.offset);
        std::vector<unsigned char> encrypted_data(sceseg.size);
        infile.read(reinterpret_cast<char *>(encrypted_data.data()), sceseg.size);

        std::vector<unsigned char> decrypted_data(sceseg.size + EVP_MAX_BLOCK_LENGTH);
        int dec_len = 0;
        int final_len = 0;
        if (!outfile || !infile || EVP_DecryptInit_ex(cipher_ctx, cipher, nullptr, reinterpret_cast<const unsigned char *>(sceseg.key.data()), reinterpret_cast<const unsigned char *>(sceseg.iv.data())) != 1
            || EVP_CIPHER_CTX_set_padding(cipher_ctx, 0) != 1
            || EVP_DecryptUpdate(cipher_ctx, decrypted_data.data(), &dec_len, encrypted_data.data(), static_cast<int>(sceseg.size)) != 1
            || EVP_DecryptFinal_ex(cipher_ctx, decrypted_data.data() + dec_len, &final_len) != 1) {
            LOG_ERROR("Failed to decrypt firmware package: {}", fs_utils::path_to_utf8(filename));
            success = false;
            break;
        }
        decrypted_data.resize(dec_len + final_len);

        if (sceseg.compressed) {
            const std::string decompressed_data = decompress_segments(decrypted_data, decrypted_data.size());
            if (decompressed_data.empty()) {
                LOG_ERROR("Failed to decompress firmware package: {}", fs_utils::path_to_utf8(filename));
                success = false;
                break;
            }
            outfile.write(decompressed_data.c_str(), decompressed_data.size());
        } else {
            outfile.write(reinterpret_cast<char *>(decrypted_data.data()), sceseg.size);
        }
        outfile.close();
        if (!outfile) {
            LOG_ERROR("Failed to write decrypted firmware package: {}", fs_utils::path_to_utf8(filename));
            success = false;
            break;
        }
    }

    EVP_CIPHER_CTX_free(cipher_ctx);
    EVP_CIPHER_free(cipher);
    return success;
}

static bool join_files(const fs::path &path, const std::string &filename, const fs::path &output) {
    std::vector<fs::path> files;

    for (auto &p : fs::directory_iterator(path)) {
        if (p.path().filename().string().starts_with(filename)) {
            files.push_back(p.path());
        }
    }

    std::ranges::sort(files);

    std::ofstream fileout(output, std::ios::binary);
    if (!fileout) {
        LOG_ERROR("Failed to create firmware image: {}", fs_utils::path_to_utf8(output));
        return false;
    }
    for (const auto &file : files) {
        std::vector<char> buffer(0);
        if (!fs_utils::read_data(file, buffer)) {
            LOG_ERROR("Failed to read firmware segment: {}", fs_utils::path_to_utf8(file));
            return false;
        }
        fileout.write(buffer.data(), buffer.size());
        if (!fileout) {
            LOG_ERROR("Failed to write firmware image: {}", fs_utils::path_to_utf8(output));
            return false;
        }
    }
    fileout.close();
    if (!fileout) {
        LOG_ERROR("Failed to finish firmware image: {}", fs_utils::path_to_utf8(output));
        return false;
    }
    return true;
}

static bool decrypt_pup_packages(const fs::path &src, const fs::path &dest, KeyStore &SCE_KEYS) {
    std::vector<fs::path> pkgfiles;

    for (const auto &p : fs::directory_iterator(src)) {
        const auto name = p.path().filename().string();
        if (name.starts_with("os0-") || name.starts_with("pd0-") || name.starts_with("vs0-") || name.starts_with("sa0-"))
            pkgfiles.push_back(p.path().filename());
    }

    for (const auto &filename : pkgfiles) {
        const fs::path &filepath = src / filename;
        std::ifstream infile(filepath, std::ios::binary);
        if (!decrypt_segments(infile, dest, filename, SCE_KEYS))
            return false;
        infile.close();
    }

    return join_files(dest, "os0-", dest / "os0.img")
        && join_files(dest, "pd0-", dest / "pd0.img")
        && join_files(dest, "vs0-", dest / "vs0.img")
        && join_files(dest, "sa0-", dest / "sa0.img");
}

struct PupIdentity {
    uint32_t firmware_version;
    uint32_t build_number;
    std::optional<uint32_t> os0_version;
    bool has_sa0 = false;
};

static std::optional<PupIdentity> read_pup_identity(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    std::array<char, 0x80> header{};
    if (!input.read(header.data(), header.size()) || memcmp(header.data(), "SCEUF", 5) != 0) {
        LOG_ERROR("Invalid or unreadable PUP: {}", fs_utils::path_to_utf8(path));
        return std::nullopt;
    }
    PupIdentity identity{};
    memcpy(&identity.firmware_version, header.data() + 0x10, sizeof(identity.firmware_version));
    memcpy(&identity.build_number, header.data() + 0x14, sizeof(identity.build_number));
    uint32_t count = 0;
    memcpy(&count, header.data() + 0x18, sizeof(count));
    input.seekg(0, std::ios::end);
    const auto length = input.tellg();
    if (length < static_cast<std::streamoff>(header.size())
        || count > (static_cast<uint64_t>(length) - header.size()) / 0x20) {
        LOG_ERROR("Invalid PUP file table: {}", fs_utils::path_to_utf8(path));
        return std::nullopt;
    }
    for (uint32_t i = 0; i < count; ++i) {
        std::array<char, 0x20> record{};
        input.seekg(0x80 + static_cast<uint64_t>(i) * record.size());
        if (!input.read(record.data(), record.size())) {
            LOG_ERROR("Failed to read PUP file table: {}", fs_utils::path_to_utf8(path));
            return std::nullopt;
        }
        uint64_t offset = 0;
        uint64_t size = 0;
        memcpy(&offset, record.data() + 8, sizeof(offset));
        memcpy(&size, record.data() + 16, sizeof(size));
        if (offset > static_cast<uint64_t>(length) || size > static_cast<uint64_t>(length) - offset) {
            LOG_ERROR("Invalid PUP entry range: {}", fs_utils::path_to_utf8(path));
            return std::nullopt;
        }
        if (size < SceHeader::Size)
            continue;
        std::array<char, SceHeader::Size> sce_header{};
        input.seekg(offset);
        if (!input.read(sce_header.data(), sce_header.size())) {
            LOG_ERROR("Failed to read PUP entry: {}", fs_utils::path_to_utf8(path));
            return std::nullopt;
        }
        uint32_t magic = 0, version = 0, flags = 0;
        uint64_t metadata = 0;
        memcpy(&magic, sce_header.data(), 4);
        memcpy(&version, sce_header.data() + 4, 4);
        memcpy(&flags, sce_header.data() + 8, 4);
        memcpy(&metadata, sce_header.data() + 16, 8);
        if (magic != SCE_MAGIC || version != 3 || flags != 0x30040)
            continue;
        if (metadata > size || size - metadata < 8) {
            LOG_ERROR("Invalid SPKG header in PUP: {}", fs_utils::path_to_utf8(path));
            return std::nullopt;
        }
        uint32_t type = 0;
        input.seekg(offset + metadata + 4);
        if (!input.read(reinterpret_cast<char *>(&type), sizeof(type))) {
            LOG_ERROR("Failed to read SPKG type in PUP: {}", fs_utils::path_to_utf8(path));
            return std::nullopt;
        }
        if (type == static_cast<uint32_t>(SpkgType::OS0)) {
            if (size - metadata < 24) {
                LOG_ERROR("Truncated OS0 SPKG version in PUP: {}", fs_utils::path_to_utf8(path));
                return std::nullopt;
            }
            uint64_t version = 0;
            input.seekg(offset + metadata + 16);
            if (!input.read(reinterpret_cast<char *>(&version), sizeof(version))
                || version > UINT32_MAX || version == 0 || version == syscon_nvs::UNPROGRAMMED) {
                LOG_ERROR("Invalid OS0 SPKG version in PUP: {}", fs_utils::path_to_utf8(path));
                return std::nullopt;
            }
            const auto os0_version = static_cast<uint32_t>(version);
            if (identity.os0_version && *identity.os0_version != os0_version) {
                LOG_ERROR("Inconsistent OS0 SPKG versions in PUP: {}", fs_utils::path_to_utf8(path));
                return std::nullopt;
            }
            identity.os0_version = os0_version;
        }
        identity.has_sa0 |= type == static_cast<uint32_t>(SpkgType::SA0);
    }
    return identity;
}

static std::string install_one_pup(const fs::path &vita_fs_path, const fs::path &pup_path,
    const std::function<void(uint32_t)> &progress_callback, bool require_sa0) {
    fs::path pup_dec_root = vita_fs_path / "PUP_DEC";
    std::error_code error;
    if (!fs::create_directory(pup_dec_root, error)) {
        LOG_ERROR("Cannot create firmware temporary directory {}: {}", fs_utils::path_to_utf8(pup_dec_root),
            error ? error.message() : "path already exists; preserve or remove it manually");
        return {};
    }

    const auto update_progress = [&](const uint32_t progress) {
        if (progress_callback)
            progress_callback(progress);
    };

    LOG_INFO("Extracting {} to {}", pup_path, pup_dec_root);

    const auto pup_dest = pup_dec_root / "PUP";
    fs::create_directory(pup_dest);
    update_progress(10);

    if (!extract_pup_files(pup_path, pup_dest))
        return {};
    std::optional<Sa0Package> sa0;
    if (require_sa0) {
        sa0 = inspect_sa0_package(pup_dest);
        if (!sa0)
            return {};
    }
    update_progress(20);

    const auto pup_dec = pup_dec_root / "PUP_dec";
    fs::create_directory(pup_dec);

    KeyStore SCE_KEYS;
    register_keys(SCE_KEYS, 0);

    update_progress(30);
    if (!decrypt_pup_packages(pup_dest, pup_dec, SCE_KEYS))
        return {};
    if (sa0) {
        for (const auto &chunk : sa0->chunks) {
            std::error_code file_error;
            const auto size = fs::file_size(pup_dec / fs_utils::path_concat(chunk.name, ".seg02"), file_error);
            if (file_error || size != chunk.size) {
                LOG_ERROR("Incorrect extracted sa0 chunk size: {}", fs_utils::path_to_utf8(chunk.name));
                return {};
            }
        }
    }

    update_progress(70);
    if (require_sa0 && fs::file_size(pup_dec / "sa0.img") == 0) {
        LOG_ERROR("The SYS PUP contains no sa0 firmware image: {}", fs_utils::path_to_utf8(pup_path));
        return {};
    }

    if (fs::file_size(pup_dec / "os0.img") == 0 && fs::file_size(pup_dec / "pd0.img") == 0
        && fs::file_size(pup_dec / "sa0.img") == 0 && fs::file_size(pup_dec / "vs0.img") == 0) {
        LOG_ERROR("PUP contains no supported firmware partition: {}", fs_utils::path_to_utf8(pup_path));
        return {};
    }
    if (fs::file_size(pup_dec / "os0.img") > 0 && !extract_fat(pup_dec, "os0.img", vita_fs_path))
        return {};
    if (fs::file_size(pup_dec / "pd0.img") > 0)
        exfat::extract_exfat(pup_dec, "pd0.img", vita_fs_path);
    if (sa0) {
        const auto invalidated = syscon_nvs::write_u32(vita_fs_path, syscon_nvs::SYSDATA_VERSION_SECTOR,
            syscon_nvs::SYSDATA_VERSION_OFFSET, syscon_nvs::UNPROGRAMMED);
        if (!invalidated) {
            LOG_ERROR("Cannot prepare virtual SNVS before sa0 installation: {}", invalidated.message);
            return {};
        }
        if (!extract_fat(pup_dec, "sa0.img", vita_fs_path))
            return {};
    }
    if (fs::file_size(pup_dec / "vs0.img") > 0 && !extract_fat(pup_dec, "vs0.img", vita_fs_path))
        return {};
    // get firmware version
    std::string fw_version;
    std::ifstream versionFile(pup_dest / "version.txt");
    if (versionFile.is_open()) {
        std::getline(versionFile, fw_version);
        versionFile.close();
    } else {
        LOG_ERROR("Firmware Version file not found!");
        return {};
    }
    if (fw_version.empty()) {
        LOG_ERROR("Firmware Version file is empty!");
        return {};
    }

    if (sa0) {
        const auto stored = syscon_nvs::write_u32(vita_fs_path, syscon_nvs::SYSDATA_VERSION_SECTOR,
            syscon_nvs::SYSDATA_VERSION_OFFSET, sa0->version);
        if (!stored) {
            LOG_ERROR("sa0 was extracted but its virtual SNVS version could not be saved: {}", stored.message);
            return {};
        }
        LOG_INFO("Stored sa0 package version 0x{:08X} in virtual SNVS; PUP signatures are not verified", sa0->version);
    }

    fs::remove_all(pup_dec_root);
    update_progress(100);

    return fw_version;
}

std::string install_pup(const fs::path &vita_fs_path, const fs::path &pup_path, const std::function<void(uint32_t)> &progress_callback) {
    const auto identity = read_pup_identity(pup_path);
    if (!identity)
        return {};

    const std::string version = install_one_pup(vita_fs_path, pup_path, progress_callback, identity->has_sa0);
    if (version.empty())
        return {};
    if (identity->os0_version) {
        const auto stored = syscon_nvs::write_os0_sw_version(vita_fs_path, *identity->os0_version);
        if (!stored) {
            LOG_ERROR("OS0 was extracted but its virtual SNVS version could not be saved: {}", stored.message);
            return {};
        }
        LOG_INFO("Stored OS0 SPKG version 0x{:08X} in virtual SNVS at {}", *identity->os0_version,
            fs_utils::path_to_utf8(syscon_nvs::storage_path(vita_fs_path)));
    }
    return version;
}

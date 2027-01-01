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
 * @file vci.cpp
 * @brief GcToolKit Vita Cartridge Image (`.vci`) handling
 *
 * Reference implementation: https://github.com/oestriot/VCI-TOOLS
 * (gc2nonpdrm.c + lib/gcauthmgr.c + lib/npdrm.c). Pipeline:
 *   VCI header -> cart_secret = SHA256(CMD56 keys) -> parse SceMBR ->
 *   extract gro0 (exFAT) -> read on-card RIF -> derive klicensee ->
 *   write a NoNpDrm work.bin -> reuse decrypt_install_nonpdrm() for the PFS.
 *
 * open_vci_image() runs the same card without installing it: gro0 is read in
 * place and each PFS sector is decrypted when the guest reads it.
 */

#include <CryptoOperationsFactory.h>
#include <F00DKeyEncryptorFactory.h>
#include <FilesDbParser.h>
#include <FlagOperations.h>
#include <PfsCryptEngine.h>
#include <PfsKeyGenerator.h>
#include <UnicvDbTypes.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <config/state.h>
#include <emuenv/state.h>
#include <io/app_image.h>
#include <io/functions.h>

#include <packages/exfat.h>
#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <packages/sfo.h>
#include <packages/vci.h>

#include <util/bytes.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <vector>

// cart_secret = SHA256(packet20_key || packet18_key)  (0x40 -> 0x20)
static void get_cart_secret(const GcCmd56Keys &keys, uint8_t out[0x20]) {
    unsigned int len = 0;
    EVP_Digest(&keys, sizeof(keys), out, &len, EVP_sha256(), nullptr);
}

static bool decrypt_klicensee(const uint8_t cart_secret[0x20], const SceNpDrmLicense &license, uint8_t klicensee[0x10]) {
    VciBindData bind{};
    memcpy(bind.cart_secret, cart_secret, sizeof(bind.cart_secret));
    memcpy(bind.license, &license, sizeof(bind.license));

    uint8_t bind_hmac[0x20] = {};
    unsigned int hlen = 0;
    if (!HMAC(EVP_sha256(), BIND_KEY, sizeof(BIND_KEY),
            reinterpret_cast<const uint8_t *>(&bind), sizeof(bind), bind_hmac, &hlen)
        || hlen != sizeof(bind_hmac))
        return false;

    const uint8_t *aes_key = bind_hmac;
    const uint8_t *aes_iv = bind_hmac + 0x10;

    uint8_t buf[0x20];
    memcpy(buf, &license.key2, sizeof(buf));

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return false;
    int outl = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, aes_key, aes_iv) == 1;
    if (ok) {
        EVP_CIPHER_CTX_set_padding(ctx, 0);
        ok = EVP_DecryptUpdate(ctx, buf, &outl, buf, sizeof(buf)) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok || outl != sizeof(buf))
        return false;

    memcpy(klicensee, buf, 0x10); // klicensee is the first 16 bytes
    return true;
}

// Locate the gro0 (exFAT) partition in the raw card image (byte offsets).
static bool find_gro0(const SceMbr &mbr, uint64_t &offset, uint64_t &size) {
    if (memcmp(mbr.magic, SCE_MBR_MAGIC, sizeof(mbr.magic)) != 0) {
        LOG_ERROR("VCI image does not contain a valid SceMBR");
        return false;
    }
    for (const auto &p : mbr.partitions) {
        if (p.offset == 0 && p.size == 0)
            break; // end of table
        if (p.code == ScePartitionCode_GRO0 && p.type == ScePartitionType_EXFAT) {
            offset = static_cast<uint64_t>(p.offset) * SECTOR_SIZE;
            size = static_cast<uint64_t>(p.size) * SECTOR_SIZE;
            return true;
        }
    }
    LOG_ERROR("VCI: no gro0/exFAT partition found in partition table");
    return false;
}

static SceNpDrmLicense make_nonpdrm_license(const SceNpDrmLicense &old_license, const uint8_t klicensee[0x10]) {
    SceNpDrmLicense lic{};
    lic.aid = 0x0123456789ABCDEFLL;
    lic.version = byte_swap<uint16_t>(1);
    lic.version_flag = byte_swap<uint16_t>(1);
    lic.type = byte_swap<uint16_t>(1);
    const uint16_t lf_host = byte_swap<uint16_t>(old_license.flags);
    lic.flags = byte_swap<uint16_t>(static_cast<uint16_t>(lf_host & ~0x400u));
    lic.flags2 = old_license.flags2;
    const uint32_t sku = byte_swap<uint32_t>(static_cast<uint32_t>(old_license.sku_flag));
    lic.sku_flag = static_cast<int32_t>(byte_swap<uint32_t>((sku == 1 || sku == 3) ? 3u : 0u));
    memcpy(lic.content_id, old_license.content_id, sizeof(lic.content_id));
    memcpy(lic.key, klicensee, sizeof(lic.key));
    return lic;
}

// Build a NoNpDrm work.bin from the on-card RIF + derived klicensee.
static void write_nonpdrm_license(const SceNpDrmLicense &old_license, const uint8_t klicensee[0x10], const fs::path &work_bin_path) {
    const SceNpDrmLicense lic = make_nonpdrm_license(old_license, klicensee);

    fs::create_directories(work_bin_path.parent_path());
    std::ofstream out(work_bin_path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(&lic), sizeof(lic));
}

bool install_vci(const fs::path &vci_path, EmuEnvState &emuenv, const std::function<void(float)> &progress_callback) {
    const auto progress = [&](float v) { if (progress_callback) progress_callback(v); };

    // 1) Open the .vci image
    std::ifstream img(vci_path, std::ios::binary);
    if (!img) {
        LOG_CRITICAL("Failed to open VCI file: {}", fs_utils::path_to_utf8(vci_path));
        return false;
    }
    progress(0);
    LOG_INFO("Installing VCI: {}", fs_utils::path_to_utf8(vci_path));

    // 2) Header: validate magic/version and derive cart_secret from the CMD56 keys
    VciHeader hdr{};
    img.read(reinterpret_cast<char *>(&hdr), sizeof(hdr));
    if (memcmp(hdr.magic, VCI_MAGIC, sizeof(hdr.magic)) != 0 || hdr.major_version != VCI_MAJOR_VER) {
        LOG_ERROR("Not a valid VCI file (bad magic/version)");
        return false;
    }
    LOG_INFO("VCI header: version {}.{}, device size 0x{:X} bytes", hdr.major_version, hdr.minor_version, hdr.device_size);
    uint8_t cart_secret[0x20];
    get_cart_secret(hdr.keys, cart_secret);
    LOG_INFO("Derived cart_secret from CMD56 keys");

    // 3) SceMBR: locate the gro0 (exFAT) partition in the raw card image
    SceMbr mbr{};
    img.read(reinterpret_cast<char *>(&mbr), sizeof(mbr));
    uint64_t gro_off = 0, gro_size = 0;
    if (!find_gro0(mbr, gro_off, gro_size))
        return false;
    LOG_INFO("Found gro0 (exFAT) partition: card offset 0x{:X}, size 0x{:X} bytes ({} MiB)", gro_off, gro_size, gro_size >> 20);

    // 4) Carve gro0 out into a standalone exFAT image (long step: 0..30%)
    const auto staging = emuenv.cache_path / "VCI_TMP";
    fs::remove_all(staging);
    fs::create_directories(staging);
    const auto gro_img = staging / "gro0.img"; // substr(0,3) -> "gro" output dir
    {
        std::ofstream o(gro_img, std::ios::binary);
        img.seekg(VCI_HEADER_SIZE + gro_off, std::ios::beg);
        std::vector<char> buf(1 << 20);
        uint64_t copied = 0;
        while (copied < gro_size) {
            const auto n = static_cast<std::streamsize>(std::min<uint64_t>(gro_size - copied, buf.size()));
            img.read(buf.data(), n);
            o.write(buf.data(), n);
            copied += n;
            progress(copied / static_cast<float>(gro_size) * 30.f);
        }
    }
    LOG_INFO("Carved gro0 image: {} ({} bytes)", fs_utils::path_to_utf8(gro_img), gro_size);

    // 5) Extract the exFAT tree (gives /app/<tid> + /license/app/<tid>/*.rif)
    exfat::extract_exfat(staging, "gro0.img", staging);
    const auto gro_root = staging / "gro"; // exfat::extract_exfat output root
    if (fs::is_directory(gro_root)) {
        std::string entries;
        for (const auto &e : fs::directory_iterator(gro_root))
            entries += (entries.empty() ? "" : ", ") + e.path().filename().string() + (e.is_directory() ? "/" : "");
        LOG_INFO("Extracted gro0 root entries: [{}]", entries);
    } else {
        LOG_ERROR("VCI: exFAT extraction produced no output at {}", fs_utils::path_to_utf8(gro_root));
    }
    progress(40);

    // 6) Resolve the title id from the extracted /app folder
    std::string title_id;
    const auto app_root = gro_root / "app";
    if (fs::is_directory(app_root)) {
        for (const auto &e : fs::directory_iterator(app_root)) {
            if (e.is_directory()) {
                title_id = e.path().filename().string();
                break;
            }
        }
    } else {
        LOG_ERROR("VCI: expected app folder not found at {}", fs_utils::path_to_utf8(app_root));
    }
    if (title_id.empty()) {
        LOG_ERROR("VCI: failed to determine title id from gro0:/app");
        return false;
    }
    LOG_INFO("VCI title id: {}", title_id);
    const auto title_src = app_root / title_id;

    // 7) Load param.sfo to fill app_info (mirrors install_pkg)
    const auto param_sfo = title_src / "sce_sys" / "param.sfo";
    if (!fs::exists(param_sfo)) {
        LOG_ERROR("VCI: param.sfo not found at {}", fs_utils::path_to_utf8(param_sfo));
        return false;
    }
    vfs::FileBuffer param;
    if (!fs_utils::read_data(param_sfo, param)) {
        LOG_ERROR("VCI: failed to read param.sfo at {}", fs_utils::path_to_utf8(param_sfo));
        fs::remove_all(staging);
        return false;
    }

    if (!sfo::get_param_info(emuenv.app_info, param, emuenv.cfg.sys_lang) || emuenv.app_info.app_title_id.empty()) {
        LOG_ERROR("VCI: param.sfo at {} is invalid or has no title ID", fs_utils::path_to_utf8(param_sfo));
        fs::remove_all(staging);
        return false;
    }
    LOG_INFO("Found {} [{}], category: {}, content id: {}", emuenv.app_info.app_title, emuenv.app_info.app_title_id, emuenv.app_info.app_category, emuenv.app_info.app_content_id);

    // 8) Choose the ux0 destination (a cart image is always a full app)
    auto path{ emuenv.vita_fs_path / "ux0" };
    path /= fs::path("app") / emuenv.app_info.app_title_id;
    if (fs::exists(path)) {
        std::error_code error;
        fs_utils::remove_tree(path, error);
        if (error) {
            LOG_ERROR("VCI: failed to remove {}: {}", path, error.message());
            fs::remove_all(staging);
            return false;
        }
    }
    emuenv.app_info.app_title += " (App)";

    // 9) Read the on-card RIF: gro0:/license/app/<title_id>/<*.rif>
    SceNpDrmLicense card_license{};
    bool have_license = false;
    const auto lic_dir = gro_root / "license" / "app" / title_id;
    if (fs::is_directory(lic_dir)) {
        for (const auto &e : fs::directory_iterator(lic_dir)) {
            if (e.is_regular_file()) {
                std::ifstream lf(e.path(), std::ios::binary);
                lf.read(reinterpret_cast<char *>(&card_license), sizeof(card_license));
                have_license = lf.gcount() == sizeof(card_license);
                if (have_license)
                    LOG_INFO("Found license file: {}", fs_utils::path_to_utf8(e.path()));
                break;
            }
        }
    }
    if (!have_license) {
        LOG_ERROR("VCI: failed to read on-card RIF for {} (looked in {})", title_id, fs_utils::path_to_utf8(lic_dir));
        return false;
    }

    // 10) Derive klicensee and synthesize a NoNpDrm work.bin in the staged app
    uint8_t klicensee[0x10];
    if (!decrypt_klicensee(cart_secret, card_license, klicensee)) {
        LOG_ERROR("VCI: failed to derive klicensee");
        return false;
    }
    write_nonpdrm_license(card_license, klicensee, title_src / "sce_sys" / "package" / "work.bin");
    progress(50);

    // 11) Copy the staged app into ux0 (copy, not rename, so it works across volumes)
    fs::create_directories(path);
    if (!fs_utils::copy_directory_contents(title_src, path)) {
        LOG_ERROR("VCI: failed to copy app into {}", fs_utils::path_to_utf8(path));
        fs::remove_all(staging);
        return false;
    }
    progress(60);

    // 12) PFS stage: decrypt in place + install the license (shared NoNpDrm tail)
    const fs::path drmlicpath = path / "sce_sys" / "package" / "work.bin";
    const auto decrypt_progress = [&](float frac) { progress(60.f + frac * 40.f); };
    if (!decrypt_install_nonpdrm(emuenv, drmlicpath, path, decrypt_progress)) {
        LOG_ERROR("VCI: failed to decrypt {} [{}]", emuenv.app_info.app_title, emuenv.app_info.app_title_id);
        std::error_code error;
        fs_utils::remove_tree(path, error);
        LOG_WARN_IF(error, "Failed to remove {}: {}", path, error.message());
        fs::remove_all(staging);
        return false;
    }

    fs::remove_all(staging);
    progress(100);
    LOG_INFO("{} [{}] installed successfully!", emuenv.app_info.app_title, emuenv.app_info.app_title_id);
    return true;
}

namespace {

struct Extent {
    uint64_t offset; // from the start of the .vci file
    uint64_t size;
};

struct ExFatEntry {
    std::string name;
    bool is_directory = false;
    bool contiguous = false;
    uint32_t first_cluster = 0;
    uint64_t size = 0;
};

class ExFatVolume {
    std::ifstream &img;
    uint64_t base = 0;
    uint64_t volume_size = 0;
    uint64_t cluster_size = 0;
    uint64_t heap_offset = 0;
    uint32_t cluster_count = 0;
    uint32_t root_cluster = 0;
    std::vector<uint32_t> fat;

    bool read_at(const uint64_t offset, void *data, const size_t size) const {
        img.clear();
        img.seekg(base + offset);
        img.read(static_cast<char *>(data), size);
        return static_cast<size_t>(img.gcount()) == size;
    }

    bool valid_cluster(const uint32_t cluster) const {
        return (cluster >= 2) && (cluster - 2 < cluster_count);
    }

public:
    explicit ExFatVolume(std::ifstream &img)
        : img(img) {}

    bool open(const uint64_t volume_offset, const uint64_t size) {
        base = volume_offset;
        volume_size = size;

        ExFATSuperBlock sb{};
        if (!read_at(0, &sb, sizeof(sb)) || (memcmp(sb.oem_name, "EXFAT   ", sizeof(sb.oem_name)) != 0)
            || (sb.sector_bits < 9) || (sb.sector_bits > 12) || (sb.sector_bits + sb.spc_bits > 25)) {
            LOG_ERROR("VCI: gro0 is not a valid exFAT volume");
            return false;
        }

        const uint64_t sector_size = 1ULL << sb.sector_bits;
        cluster_size = sector_size << sb.spc_bits;
        heap_offset = sb.cluster_sector_start * sector_size;
        cluster_count = sb.cluster_count;
        root_cluster = sb.rootdir_cluster;

        // exFAT has no more clusters than this, and the count of entries then fits in 32 bits
        constexpr uint32_t max_cluster_count = 0xFFFFFFF5;
        const uint64_t fat_entries = static_cast<uint64_t>(cluster_count) + 2;
        const uint64_t fat_size = fat_entries * sizeof(uint32_t);
        const uint64_t fat_offset = sb.fat_sector_start * sector_size;
        if ((cluster_count > max_cluster_count) || (fat_size > sb.fat_sector_count * sector_size) || (fat_offset > volume_size) || (fat_size > volume_size - fat_offset)) {
            LOG_ERROR("VCI: the exFAT allocation table does not fit in gro0");
            return false;
        }

        fat.resize(static_cast<size_t>(fat_entries));
        return read_at(fat_offset, fat.data(), fat.size() * sizeof(uint32_t));
    }

    // size is ignored for a chained directory, which ends with its cluster chain
    std::vector<Extent> get_extents(const ExFatEntry &entry) const {
        std::vector<Extent> extents;
        if (!valid_cluster(entry.first_cluster))
            return extents;

        const auto cluster_offset = [&](const uint32_t cluster) {
            return base + heap_offset + (cluster - 2) * cluster_size;
        };

        if (entry.contiguous) {
            if (heap_offset + (entry.first_cluster - 2) * cluster_size + entry.size <= volume_size)
                extents.push_back({ cluster_offset(entry.first_cluster), entry.size });
            return extents;
        }

        uint64_t remaining = entry.is_directory ? UINT64_MAX : entry.size;
        uint32_t cluster = entry.first_cluster;
        for (uint32_t count = 0; (remaining > 0) && valid_cluster(cluster) && (count < cluster_count); count++) {
            const uint64_t size = std::min(remaining, cluster_size);
            const uint64_t offset = cluster_offset(cluster);
            if (!extents.empty() && (extents.back().offset + extents.back().size == offset))
                extents.back().size += size;
            else
                extents.push_back({ offset, size });
            remaining -= size;
            cluster = fat[cluster];
        }
        if (!entry.is_directory && (remaining > 0))
            extents.clear();

        return extents;
    }

    ExFatEntry root() const {
        return { .is_directory = true, .first_cluster = root_cluster };
    }

    std::vector<ExFatEntry> read_directory(const ExFatEntry &dir) const {
        constexpr uint64_t max_directory_size = 256ULL << 20;
        std::vector<uint8_t> data;
        for (const auto &extent : get_extents(dir)) {
            if (data.size() + extent.size > max_directory_size)
                return {};
            const auto pos = data.size();
            data.resize(pos + extent.size);
            if (!read_at(extent.offset - base, data.data() + pos, extent.size))
                return {};
        }

        std::vector<ExFatEntry> entries;
        constexpr size_t entry_size = sizeof(ExFATFileEntry);
        for (size_t pos = 0; pos + entry_size <= data.size(); pos += entry_size) {
            const uint8_t type = data[pos];
            if (type == 0)
                break;
            if (type != EXFAT_ENTRY_FILE)
                continue;

            ExFATFileEntry file;
            memcpy(&file, &data[pos], sizeof(file));
            const size_t end = pos + (static_cast<size_t>(file.continuations) + 1) * entry_size;
            if ((file.continuations < 2) || (end > data.size()) || (data[pos + entry_size] != EXFAT_ENTRY_FILE_INFO))
                continue;

            ExFATFileEntryInfo info;
            memcpy(&info, &data[pos + entry_size], sizeof(info));

            std::u16string name;
            for (size_t name_pos = pos + 2 * entry_size; (name_pos < end) && (data[name_pos] == EXFAT_ENTRY_FILE_NAME); name_pos += entry_size) {
                ExFATEntryName part;
                memcpy(&part, &data[name_pos], sizeof(part));
                name.append(reinterpret_cast<const char16_t *>(part.name), EXFAT_ENAME_MAX);
            }
            name.resize(std::min<size_t>(name.size(), info.name_length));

            entries.push_back({ .name = string_utils::utf16_to_utf8(name),
                .is_directory = (file.attrib & EXFAT_ATTRIB_DIR) != 0,
                .contiguous = (info.flags & 2) != 0,
                .first_cluster = info.start_cluster,
                .size = info.size });
            pos = end - entry_size;
        }

        return entries;
    }
};

struct VciNode {
    std::string name;
    bool is_directory = false;
    bool encrypted = false;
    uint64_t size = 0;
    uint32_t sector_size = 0;
    std::array<uint8_t, 0x10> tweak_key{};
    std::vector<Extent> extents;
    std::vector<std::string> children;
};

struct VciTree {
    fs::path path;
    std::array<uint8_t, 0x10> data_key{};
    // keyed by the lower case path from the app root
    std::map<std::string, VciNode, std::less<>> nodes;
};

std::string normalize_path(const std::string_view path) {
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start <= path.size()) {
        auto end = path.find_first_of("/\\", start);
        if (end == std::string_view::npos)
            end = path.size();
        const auto part = path.substr(start, end - start);
        if (part == "..") {
            if (!parts.empty())
                parts.pop_back();
        } else if (!part.empty() && (part != ".")) {
            parts.push_back(part);
        }
        start = end + 1;
    }

    std::string result;
    for (const auto &part : parts) {
        if (!result.empty())
            result += '/';
        result += part;
    }
    return string_utils::tolower(result);
}

bool read_extents(std::ifstream &img, const std::vector<Extent> &extents, uint64_t offset, uint8_t *data, size_t size) {
    for (const auto &extent : extents) {
        if (size == 0)
            break;
        if (offset >= extent.size) {
            offset -= extent.size;
            continue;
        }
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(size, extent.size - offset));
        img.clear();
        img.seekg(extent.offset + offset);
        img.read(reinterpret_cast<char *>(data), chunk);
        if (static_cast<size_t>(img.gcount()) != chunk)
            return false;
        data += chunk;
        size -= chunk;
        offset = 0;
    }
    return size == 0;
}

struct CipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX *ctx) const {
        EVP_CIPHER_CTX_free(ctx);
    }
};
using CipherCtx = std::unique_ptr<EVP_CIPHER_CTX, CipherCtxDeleter>;

class VciFile : public AppImageFile {
    std::shared_ptr<const VciTree> tree;
    const VciNode &node;
    std::ifstream img;
    CipherCtx cbc;
    CipherCtx ecb;
    std::vector<uint8_t> sector_cache;
    uint64_t cached_sector = UINT64_MAX;

    // AES-CBC with the sector offset as IV; a partial last block is xored with
    // the encrypted previous cipher block (or IV), as psvpfsparser's AESCBCDecryptWithKeygen_base
    bool decrypt_sector(const uint64_t sector, uint8_t *data, const size_t size) {
        std::array<uint8_t, 0x10> iv{};
        const uint64_t tweak = sector * node.sector_size;
        for (int i = 0; i < 8; i++)
            iv[i] = static_cast<uint8_t>(tweak >> (8 * i));
        for (int i = 0; i < 0x10; i++)
            iv[i] ^= node.tweak_key[i];

        const size_t block_size = size & ~static_cast<size_t>(0xF);
        const size_t tail_size = size & 0xF;
        auto tail_iv = iv;
        int out_len = 0;
        if (block_size != 0) {
            if (tail_size != 0)
                memcpy(tail_iv.data(), data + block_size - 0x10, 0x10);
            if ((EVP_DecryptInit_ex(cbc.get(), nullptr, nullptr, nullptr, iv.data()) != 1)
                || (EVP_DecryptUpdate(cbc.get(), data, &out_len, data, static_cast<int>(block_size)) != 1))
                return false;
        }
        if (tail_size != 0) {
            std::array<uint8_t, 0x10> mask{};
            if (EVP_EncryptUpdate(ecb.get(), mask.data(), &out_len, tail_iv.data(), 0x10) != 1)
                return false;
            for (size_t i = 0; i < tail_size; i++)
                data[block_size + i] ^= mask[i];
        }
        return true;
    }

public:
    VciFile(std::shared_ptr<const VciTree> tree_, const VciNode &node)
        : tree(std::move(tree_))
        , node(node)
        , img(tree->path, std::ios::binary) {
        if (node.encrypted) {
            cbc.reset(EVP_CIPHER_CTX_new());
            ecb.reset(EVP_CIPHER_CTX_new());
            EVP_DecryptInit_ex(cbc.get(), EVP_aes_128_cbc(), nullptr, tree->data_key.data(), nullptr);
            EVP_CIPHER_CTX_set_padding(cbc.get(), 0);
            EVP_EncryptInit_ex(ecb.get(), EVP_aes_128_ecb(), nullptr, tree->data_key.data(), nullptr);
            EVP_CIPHER_CTX_set_padding(ecb.get(), 0);
        }
    }

    bool is_open() const {
        return img.is_open();
    }

    uint64_t size() const override {
        return node.size;
    }

    size_t read(const uint64_t offset, void *data, size_t size) override {
        if (offset >= node.size)
            return 0;
        size = static_cast<size_t>(std::min<uint64_t>(size, node.size - offset));
        auto dst = static_cast<uint8_t *>(data);

        if (!node.encrypted)
            return read_extents(img, node.extents, offset, dst, size) ? size : 0;

        size_t done = 0;
        while (done < size) {
            const uint64_t pos = offset + done;
            const uint64_t sector = pos / node.sector_size;
            const size_t in_sector = static_cast<size_t>(pos % node.sector_size);
            const size_t sector_len = static_cast<size_t>(std::min<uint64_t>(node.sector_size, node.size - sector * node.sector_size));
            const size_t chunk = std::min(size - done, sector_len - in_sector);

            if ((in_sector == 0) && (chunk == sector_len)) {
                if (!read_extents(img, node.extents, pos, dst + done, sector_len) || !decrypt_sector(sector, dst + done, sector_len))
                    break;
            } else {
                if (cached_sector != sector) {
                    cached_sector = UINT64_MAX;
                    sector_cache.resize(node.sector_size);
                    if (!read_extents(img, node.extents, sector * node.sector_size, sector_cache.data(), sector_len) || !decrypt_sector(sector, sector_cache.data(), sector_len))
                        break;
                    cached_sector = sector;
                }
                memcpy(dst + done, sector_cache.data() + in_sector, chunk);
            }
            done += chunk;
        }
        return done;
    }
};

class VciImage : public AppImage {
    std::shared_ptr<const VciTree> tree;

    const VciNode *find(const std::string_view path) const {
        const auto it = tree->nodes.find(normalize_path(path));
        return it == tree->nodes.end() ? nullptr : &it->second;
    }

public:
    explicit VciImage(std::shared_ptr<const VciTree> tree)
        : tree(std::move(tree)) {}

    const fs::path &image_path() const override {
        return tree->path;
    }

    std::optional<AppImageStat> stat(const std::string_view path) const override {
        const auto node = find(path);
        if (!node)
            return std::nullopt;
        return AppImageStat{ .is_directory = node->is_directory, .size = node->size };
    }

    std::unique_ptr<AppImageFile> open(const std::string_view path) const override {
        const auto node = find(path);
        if (!node || node->is_directory)
            return nullptr;
        auto file = std::make_unique<VciFile>(tree, *node);
        if (!file->is_open())
            return nullptr;
        return file;
    }

    std::optional<std::vector<std::string>> list(const std::string_view path) const override {
        const auto node = find(path);
        if (!node || !node->is_directory)
            return std::nullopt;
        return node->children;
    }
};

const ExFatEntry *find_entry(const std::vector<ExFatEntry> &entries, const std::string_view name) {
    const auto it = std::ranges::find_if(entries, [&](const ExFatEntry &entry) {
        return string_utils::tolower(entry.name) == name;
    });
    return it == entries.end() ? nullptr : &*it;
}

struct PfsRecord {
    uint32_t parent;
    std::string name;
    uint16_t type;
    uint64_t size;
};

// Adds the files of files.db to the tree with the keys of their unicv.db table
bool load_pfs(VciTree &tree, std::ifstream &img, const ExFatVolume &volume, const std::map<std::string, ExFatEntry> &raw_files, const uint8_t klicensee[0x10]) {
    const auto read_raw = [&](const std::string &path, std::vector<uint8_t> &data) {
        const auto it = raw_files.find(path);
        constexpr uint64_t max_db_size = 256ULL << 20;
        if ((it == raw_files.end()) || it->second.is_directory || (it->second.size > max_db_size))
            return false;
        data.resize(it->second.size);
        return read_extents(img, volume.get_extents(it->second), 0, data.data(), data.size());
    };

    std::vector<uint8_t> files_db, unicv_db;
    if (!read_raw("sce_pfs/files.db", files_db) || !read_raw("sce_pfs/unicv.db", unicv_db)) {
        LOG_ERROR("VCI: failed to read sce_pfs/files.db and unicv.db");
        return false;
    }

    sce_ng_pfs_header_t header;
    if (files_db.size() < sizeof(header)) {
        LOG_ERROR("VCI: files.db is truncated");
        return false;
    }
    memcpy(&header, files_db.data(), sizeof(header));
    if ((memcmp(header.magic, MAGIC_WORD, sizeof(header.magic)) != 0) || (header.pageSize != EXPECTED_BLOCK_SIZE)
        || (header.key_id != 0) || !img_spec_to_is_unicv(header.image_spec)) {
        LOG_ERROR("VCI: unsupported files.db (version {}, image spec {})", +header.version, +header.image_spec);
        return false;
    }

    // index of a record -> record; the root directory has index 0
    std::map<uint32_t, PfsRecord> dirs, files;
    constexpr size_t infos_offset = sizeof(sce_ng_pfs_block_header_t) + MAX_FILES_IN_BLOCK * sizeof(sce_ng_pfs_file_header_t);
    for (size_t page = header.pageSize; page + header.pageSize <= files_db.size(); page += header.pageSize) {
        sce_ng_pfs_block_header_t block;
        memcpy(&block, &files_db[page], sizeof(block));
        if (block.nFiles > MAX_FILES_IN_BLOCK)
            continue;

        for (uint32_t i = 0; i < block.nFiles; i++) {
            sce_ng_pfs_file_header_t file;
            sce_ng_pfs_file_info_t info;
            memcpy(&file, &files_db[page + sizeof(block) + i * sizeof(file)], sizeof(file));
            memcpy(&info, &files_db[page + infos_offset + i * sizeof(info)], sizeof(info));
            // the keys of the inner nodes of the tree have no type
            if ((info.idx == INVALID_FILE_INDEX) || ((info.type == sce_ng_pfs_file_types::unexisting) && (info.size == 0)))
                continue;

            const auto name_end = std::find(std::begin(file.fileName), std::end(file.fileName), 0);
            PfsRecord record{ file.index, std::string(std::begin(file.fileName), name_end), static_cast<uint16_t>(info.type), (static_cast<uint64_t>(info.padding1) << 32) | info.size };
            const uint32_t idx = info.idx;
            ((record.type & ATTR_DIR) ? dirs : files).insert_or_assign(idx, std::move(record));
        }
    }

    const auto get_path = [&](const PfsRecord &record) -> std::optional<std::string> {
        std::string path = record.name;
        uint32_t parent = record.parent;
        for (int depth = 0; parent != 0; depth++) {
            const auto dir = dirs.find(parent);
            if ((dir == dirs.end()) || (depth > 64))
                return std::nullopt;
            path = dir->second.name + '/' + path;
            parent = dir->second.parent;
        }
        return path;
    };

    const auto add_node = [&](const std::string &path, VciNode node) {
        const auto key = string_utils::tolower(path);
        const auto slash = key.find_last_of('/');
        const auto parent = tree.nodes.find(slash == std::string::npos ? std::string_view{} : std::string_view(key).substr(0, slash));
        if ((parent == tree.nodes.end()) || !parent->second.is_directory)
            return;
        if (tree.nodes.emplace(key, std::move(node)).second)
            parent->second.children.push_back(path.substr(slash == std::string::npos ? 0 : slash + 1));
    };

    tree.nodes.emplace(std::string{}, VciNode{ .is_directory = true });

    // parents first
    std::map<std::string, const PfsRecord *> dir_paths;
    for (const auto &[idx, record] : dirs) {
        if (const auto path = get_path(record))
            dir_paths.emplace(*path, &record);
    }
    for (const auto &[path, record] : dir_paths)
        add_node(path, VciNode{ .name = record->name, .is_directory = true });

    const auto cryptops = CryptoOperationsFactory::create(CryptoOperationsTypes::openssl);
    const auto f00d = F00DKeyEncryptorFactory::create(F00DEncryptorTypes::native, cryptops);
    if (f00d->encrypt_key(klicensee, 0x80, tree.data_key.data()) < 0)
        return false;

    for (const auto &[idx, record] : files) {
        const auto path = get_path(record);
        const auto raw = path ? raw_files.find(string_utils::tolower(*path)) : raw_files.end();
        if ((raw == raw_files.end()) || raw->second.is_directory) {
            LOG_WARN("VCI: {} is listed in files.db but is not on the card", record.name);
            continue;
        }

        VciNode node{ .name = record.name, .size = std::min<uint64_t>(record.size, raw->second.size) };
        node.extents = volume.get_extents(raw->second);
        node.encrypted = !(record.type & ATTR_NENC) && (node.size > 0);
        if (node.encrypted) {
            sce_iftbl_header_t table;
            const uint64_t table_offset = static_cast<uint64_t>(idx) * EXPECTED_PAGE_SIZE;
            if (table_offset + sizeof(table) > unicv_db.size()) {
                LOG_ERROR("VCI: {} has no table in unicv.db", *path);
                return false;
            }
            memcpy(&table, &unicv_db[table_offset], sizeof(table));
            if ((memcmp(table.magic, FT_MAGIC_WORD, sizeof(table.magic)) != 0) || (table.fileSectorSize < 0x10) || (table.fileSectorSize & 0xF)
                || (table.nSectors != (node.size + table.fileSectorSize - 1) / table.fileSectorSize)) {
                LOG_ERROR("VCI: the unicv.db table of {} does not match the file", *path);
                return false;
            }
            const uint32_t sector_size = table.fileSectorSize;
            node.sector_size = sector_size;

            CryptEngineData data{};
            data.klicensee = klicensee;
            data.files_salt = header.files_salt;
            data.icv_salt = idx;
            data.mode_index = img_spec_to_mode_index(header.image_spec);
            data.crypto_engine_flag = img_spec_to_crypto_engine_flag(header.image_spec);
            data.key_id = header.key_id;
            data.fs_attr = record.type;
            data.block_size = sector_size;

            derive_keys_ctx keys_ctx{};
            keys_ctx.db_type = settings_to_db_type(data.mode_index, data.fs_attr);
            keys_ctx.icv_version = table.version;
            if (has_dbseed(keys_ctx.db_type, keys_ctx.icv_version))
                memcpy(keys_ctx.dbseed, table.dbseed, sizeof(keys_ctx.dbseed));

            setup_crypt_packet_keys(cryptops, f00d, &data, &keys_ctx);
            memcpy(node.tweak_key.data(), data.tweak_enc_key, node.tweak_key.size());
        }
        add_node(*path, std::move(node));
    }

    return true;
}

// Fails on a directory that is reached twice, which a loop in a damaged image gives
bool collect_raw_files(const ExFatVolume &volume, const ExFatEntry &dir, const std::string &prefix, std::map<std::string, ExFatEntry> &raw_files, std::set<uint32_t> &visited, const int depth = 0) {
    if ((depth > 64) || !visited.insert(dir.first_cluster).second)
        return false;
    for (auto &entry : volume.read_directory(dir)) {
        const auto path = prefix + string_utils::tolower(entry.name);
        if (entry.is_directory && !collect_raw_files(volume, entry, path + '/', raw_files, visited, depth + 1))
            return false;
        raw_files.emplace(path, std::move(entry));
    }
    return true;
}

std::shared_ptr<const AppImage> read_vci_image(const fs::path &vci_path, std::string &title_id, SceNpDrmLicense &license) {
    std::ifstream img(vci_path, std::ios::binary);
    if (!img) {
        LOG_ERROR("Failed to open VCI file: {}", fs_utils::path_to_utf8(vci_path));
        return nullptr;
    }

    VciHeader hdr{};
    SceMbr mbr{};
    img.read(reinterpret_cast<char *>(&hdr), sizeof(hdr));
    img.read(reinterpret_cast<char *>(&mbr), sizeof(mbr));
    if (!img || (memcmp(hdr.magic, VCI_MAGIC, sizeof(hdr.magic)) != 0) || (hdr.major_version != VCI_MAJOR_VER)) {
        LOG_ERROR("Not a valid VCI file (bad magic/version)");
        return nullptr;
    }

    uint64_t gro_offset = 0, gro_size = 0;
    if (!find_gro0(mbr, gro_offset, gro_size))
        return nullptr;

    // The end of a trimmed image is missing, and a FAT is never read from past the file
    std::error_code size_error;
    const auto file_size = fs::file_size(vci_path, size_error);
    if (size_error || (VCI_HEADER_SIZE + gro_offset >= file_size)) {
        LOG_ERROR("VCI: gro0 is not in the file");
        return nullptr;
    }
    gro_size = std::min(gro_size, file_size - VCI_HEADER_SIZE - gro_offset);

    ExFatVolume volume(img);
    if (!volume.open(VCI_HEADER_SIZE + gro_offset, gro_size))
        return nullptr;

    const auto root = volume.read_directory(volume.root());
    const auto app_dir = find_entry(root, "app");
    const auto license_dir = find_entry(root, "license");
    const ExFatEntry *title_dir = nullptr;
    std::vector<ExFatEntry> titles;
    if (app_dir && app_dir->is_directory) {
        titles = volume.read_directory(*app_dir);
        const auto it = std::ranges::find_if(titles, &ExFatEntry::is_directory);
        title_dir = it == titles.end() ? nullptr : &*it;
    }
    if (!title_dir) {
        LOG_ERROR("VCI: failed to determine title id from gro0:/app");
        return nullptr;
    }
    title_id = title_dir->name;
    // The name becomes a part of host paths
    if ((title_id.size() != 9) || !std::all_of(title_id.begin(), title_id.end(), [](const unsigned char c) { return std::isalnum(c); })) {
        LOG_ERROR("VCI: {} is not a title id", title_id);
        return nullptr;
    }

    // gro0:/license/app/<title_id>/<*.rif>
    SceNpDrmLicense card_license{};
    bool have_license = false;
    std::vector<ExFatEntry> entries;
    const ExFatEntry *dir = license_dir;
    for (const auto &name : std::array<std::string, 2>{ "app", string_utils::tolower(title_id) }) {
        if (!dir || !dir->is_directory)
            break;
        entries = volume.read_directory(*dir);
        dir = find_entry(entries, name);
    }
    if (dir && dir->is_directory) {
        entries = volume.read_directory(*dir);
        const auto rif = std::ranges::find_if(entries, [](const ExFatEntry &entry) {
            return !entry.is_directory && (entry.size >= sizeof(SceNpDrmLicense));
        });
        if (rif != entries.end())
            have_license = read_extents(img, volume.get_extents(*rif), 0, reinterpret_cast<uint8_t *>(&card_license), sizeof(card_license));
    }
    if (!have_license) {
        LOG_ERROR("VCI: failed to read on-card RIF for {}", title_id);
        return nullptr;
    }

    uint8_t cart_secret[0x20];
    uint8_t klicensee[0x10];
    get_cart_secret(hdr.keys, cart_secret);
    if (!decrypt_klicensee(cart_secret, card_license, klicensee)) {
        LOG_ERROR("VCI: failed to derive klicensee");
        return nullptr;
    }
    license = make_nonpdrm_license(card_license, klicensee);

    std::map<std::string, ExFatEntry> raw_files;
    std::set<uint32_t> visited;
    if (!collect_raw_files(volume, *title_dir, {}, raw_files, visited)) {
        LOG_ERROR("VCI: the directories of {} are damaged", title_id);
        return nullptr;
    }

    auto tree = std::make_shared<VciTree>();
    tree->path = vci_path;
    if (!load_pfs(*tree, img, volume, raw_files, klicensee))
        return nullptr;

    LOG_INFO("Mounted VCI {} [{}], {} entries", fs_utils::path_to_utf8(vci_path), title_id, tree->nodes.size());
    return std::make_shared<VciImage>(std::move(tree));
}

} // namespace

std::shared_ptr<const AppImage> open_vci_image(const fs::path &vci_path, std::string &title_id, SceNpDrmLicense &license) {
    // A damaged image can also fail in the conversion of a name or in the key derivation
    try {
        return read_vci_image(vci_path, title_id, license);
    } catch (const std::exception &e) {
        LOG_ERROR("VCI: failed to read {}: {}", fs_utils::path_to_utf8(vci_path), e.what());
        return nullptr;
    }
}
